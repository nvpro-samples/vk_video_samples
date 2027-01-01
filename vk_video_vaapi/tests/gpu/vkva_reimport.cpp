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
 * vkva-reimport <render node | auto>: surfaces the driver exported come back to it as surfaces to decode into, as Chromium
 * brings them back when a stream changes its H.264 profile and keeps its size.
 *
 *   Pictures: the program makes its own H.264. A raw macroblock (I_PCM) carries its samples as they are, so an IDR picture
 *   of them decodes to exactly the program's pattern. A P picture of skipped macroblocks decodes to exactly its reference.
 *   First configuration, Main profile: a picture is decoded into each of five surfaces, and each surface is exported. The
 *   configuration, its context and three of the surfaces are destroyed. Then another surface is exported, so the driver
 *   knows that three exports have no surface.
 *   Second configuration, High profile: four of the buffers are imported, each in another way a client describes one:
 *   DRM_PRIME, which has no field for the modifier; DRM_PRIME_2 with an object for each plane, with one object, and with a
 *   layer for each plane. The import shows the picture its buffer holds. Video processing clears it, as Chromium does with
 *   a surface before its first decode. Then pictures are decoded into the imports, and out of one into another.
 *   The buffers: a second import of each, and the surface that was kept, show what was decoded into the first import. So
 *   the decodes wrote the buffers themselves, not copies of them. Another surface is exported many times before, as a
 *   player exports one for every frame: the driver still knows the buffers that surfaces exist for, the imports and the
 *   fifth one, whose buffer is imported now for the first time.
 *   Refusals: a description that does not fit what the driver exported, and planes in two different buffers.
 *
 * The sizes are a whole number of macroblocks, one that is not, and an odd one: a decoded picture also covers the rows and
 * columns between a surface's size and the end of its last macroblock, which the client does not know of.
 *
 * Run with LIBVA_DRIVER_NAME=vulkan and LIBVA_DRIVERS_PATH set; "auto" takes the first render node where
 * vulkan_drv_video.so initializes, and VULKAN_VA_DEVICE_UUID names the GPU. Exit status: 0 when every sample is right and
 * every refusal happens, 1 when not, 77 (skipped) without such a node, without H.264 decoding or without dma-buf export.
 */

#if VA_API_SUPPORT

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>

#include <cstdio>
#include <cstring>
#include <functional>
#include <iterator>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr int kSkip = 77;
constexpr uint64_t kModifierUnknown = 0x00ffffffffffffffull;  // DRM_FORMAT_MOD_INVALID of drm_fourcc.h
constexpr uint32_t kDrmR8 = 0x20203852;                       // the planes' own DRM formats: R8 and GR88
constexpr uint32_t kDrmGr88 = 0x38385247;

int g_failures = 0;

bool Check(bool condition, const std::string& what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what.c_str());
        g_failures++;
    }
    return condition;
}

bool Good(VAStatus status, const std::string& what) { return Check(status == VA_STATUS_SUCCESS, what + ": " + vaErrorStr(status)); }

// Component c (Y, U, V) at (x, y) of its plane in picture n. No sample is small enough to need emulation prevention.
uint8_t Sample(uint32_t c, uint32_t x, uint32_t y, uint32_t n) {
    return static_cast<uint8_t>(16 + (x * (c + 3) + y * 7 + n * 53 + c * 31) % 200);
}

// The RBSP bits of a NAL unit, after its header byte.
class Bits {
   public:
    explicit Bits(uint8_t nalHeader) : data(1, nalHeader) {}
    void U(uint32_t count, uint32_t value) {
        for (uint32_t i = count; i-- > 0;) {
            if (m_free == 0) {
                data.push_back(0);
                m_free = 8;
            }
            data.back() |= static_cast<uint8_t>(((value >> i) & 1) << --m_free);
        }
    }
    void Ue(uint32_t value) {
        uint32_t length = 0;
        while (((value + 1) >> length) > 1) {
            length++;
        }
        U(length, 0);
        U(length + 1, value + 1);
    }
    // Zeros up to the next whole byte.
    void Align() { m_free = 0; }
    void Byte(uint8_t value) { data.push_back(value); }  // where the bits are aligned
    uint32_t Count() const { return static_cast<uint32_t>(data.size() * 8) - m_free; }

    std::vector<uint8_t> data;

   private:
    uint32_t m_free = 0;  // the bits left in the last byte
};

// Decodes pictures of one slice with a configuration of its own, as a client does for each profile of a stream.
class Decoder {
   public:
    Decoder(VADisplay display, VAProfile profile, uint32_t width, uint32_t height)
        : m_display(display), m_columns((width + 15) / 16), m_rows((height + 15) / 16) {
        Good(vaCreateConfig(display, profile, VAEntrypointVLD, nullptr, 0, &m_config), "vaCreateConfig");
        Good(vaCreateContext(display, m_config, static_cast<int>(width), static_cast<int>(height), VA_PROGRESSIVE, nullptr, 0,
                             &m_context),
             "vaCreateContext");
    }
    ~Decoder() {
        vaDestroyContext(m_display, m_context);
        vaDestroyConfig(m_display, m_config);
    }
    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;

    // An IDR picture with the samples of picture n.
    VAStatus DecodePattern(VASurfaceID target, uint32_t n) {
        m_frameNum = 0;
        Bits slice(0x65);
        slice.Ue(0);             // first_mb_in_slice
        slice.Ue(7);             // slice_type: I, as every slice of the picture
        slice.Ue(0);             // pic_parameter_set_id
        slice.U(4, 0);           // frame_num
        slice.Ue(m_idrId ^= 1);  // idr_pic_id: another than the IDR picture's before
        slice.U(2, 0);           // no_output_of_prior_pics_flag, long_term_reference_flag
        slice.Ue(0);             // slice_qp_delta
        slice.Ue(1);             // disable_deblocking_filter_idc
        const uint32_t headerBits = slice.Count();
        for (uint32_t row = 0; row < m_rows; row++) {
            for (uint32_t column = 0; column < m_columns; column++) {
                slice.Ue(25);  // mb_type: I_PCM
                slice.Align();
                for (uint32_t c = 0; c < 3; c++) {
                    const uint32_t side = (c == 0) ? 16 : 8;
                    for (uint32_t i = 0; i < side * side; i++) {
                        slice.Byte(Sample(c, column * side + i % side, row * side + i / side, n));
                    }
                }
            }
        }
        return Decode(target, VA_INVALID_SURFACE, &slice, headerBits);
    }

    // A P picture that repeats reference, which has to be the picture decoded before it.
    VAStatus DecodeCopy(VASurfaceID target, VASurfaceID reference) {
        m_frameNum++;
        Bits slice(0x61);
        slice.Ue(0);             // first_mb_in_slice
        slice.Ue(5);             // slice_type: P, as every slice of the picture
        slice.Ue(0);             // pic_parameter_set_id
        slice.U(4, m_frameNum);  // frame_num
        slice.U(3, 0);           // num_ref_idx_active_override, ref_pic_list_modification, adaptive_ref_pic_marking_mode
        slice.Ue(0);             // slice_qp_delta
        slice.Ue(1);             // disable_deblocking_filter_idc
        const uint32_t headerBits = slice.Count();
        slice.Ue(m_columns * m_rows);  // mb_skip_run
        return Decode(target, reference, &slice, headerBits);
    }

   private:
    static VAPictureH264 Picture(VASurfaceID surface, uint32_t frameNum) {
        VAPictureH264 picture = {};
        picture.picture_id = surface;
        picture.flags = (surface == VA_INVALID_SURFACE) ? VA_PICTURE_H264_INVALID : VA_PICTURE_H264_SHORT_TERM_REFERENCE;
        picture.frame_idx = frameNum;
        picture.TopFieldOrderCnt = static_cast<int32_t>(2 * frameNum);  // pic_order_cnt_type 2
        picture.BottomFieldOrderCnt = picture.TopFieldOrderCnt;
        return picture;
    }

    VAStatus Decode(VASurfaceID target, VASurfaceID reference, Bits* slice, uint32_t headerBits) {
        slice->U(1, 1);  // rbsp_trailing_bits
        const bool intra = (reference == VA_INVALID_SURFACE);
        const VAPictureH264 none = Picture(VA_INVALID_SURFACE, 0);

        VAPictureParameterBufferH264 picture = {};
        picture.CurrPic = Picture(target, m_frameNum);
        std::fill(std::begin(picture.ReferenceFrames), std::end(picture.ReferenceFrames), none);
        picture.picture_width_in_mbs_minus1 = static_cast<uint16_t>(m_columns - 1);
        picture.picture_height_in_mbs_minus1 = static_cast<uint16_t>(m_rows - 1);
        picture.num_ref_frames = 1;
        picture.seq_fields.bits.chroma_format_idc = 1;
        picture.seq_fields.bits.frame_mbs_only_flag = 1;
        picture.seq_fields.bits.direct_8x8_inference_flag = 1;
        picture.seq_fields.bits.pic_order_cnt_type = 2;
        picture.pic_fields.bits.deblocking_filter_control_present_flag = 1;
        picture.pic_fields.bits.reference_pic_flag = 1;
        picture.frame_num = static_cast<uint16_t>(m_frameNum);

        VAIQMatrixBufferH264 scaling;
        memset(&scaling, 16, sizeof(scaling));

        VASliceParameterBufferH264 parameters = {};
        parameters.slice_data_size = static_cast<uint32_t>(slice->data.size());
        parameters.slice_data_flag = VA_SLICE_DATA_FLAG_ALL;
        parameters.slice_data_bit_offset = static_cast<uint16_t>(headerBits);
        parameters.slice_type = intra ? 2 : 0;
        parameters.disable_deblocking_filter_idc = 1;
        std::fill(std::begin(parameters.RefPicList0), std::end(parameters.RefPicList0), none);
        std::fill(std::begin(parameters.RefPicList1), std::end(parameters.RefPicList1), none);
        if (!intra) {
            picture.ReferenceFrames[0] = Picture(reference, m_frameNum - 1);
            parameters.RefPicList0[0] = picture.ReferenceFrames[0];
        }

        struct {
            VABufferType type;
            size_t size;
            void* data;
        } const parts[] = {{VAPictureParameterBufferType, sizeof(picture), &picture},
                           {VAIQMatrixBufferType, sizeof(scaling), &scaling},
                           {VASliceParameterBufferType, sizeof(parameters), &parameters},
                           {VASliceDataBufferType, slice->data.size(), slice->data.data()}};
        VABufferID buffers[std::size(parts)];
        int count = 0;
        VAStatus status = VA_STATUS_SUCCESS;
        for (const auto& part : parts) {
            status = vaCreateBuffer(m_display, m_context, part.type, static_cast<unsigned int>(part.size), 1, part.data,
                                    &buffers[count]);
            if (status != VA_STATUS_SUCCESS) {
                break;
            }
            count++;
        }
        if ((status == VA_STATUS_SUCCESS) && ((status = vaBeginPicture(m_display, m_context, target)) == VA_STATUS_SUCCESS)) {
            status = vaRenderPicture(m_display, m_context, buffers, count);
            const VAStatus ended = vaEndPicture(m_display, m_context);
            status = (status == VA_STATUS_SUCCESS) ? ended : status;
        }
        for (int i = 0; i < count; i++) {
            vaDestroyBuffer(m_display, buffers[i]);
        }
        return (status == VA_STATUS_SUCCESS) ? vaSyncSurface(m_display, target) : status;
    }

    VADisplay m_display;
    VAConfigID m_config = VA_INVALID_ID;
    VAContextID m_context = VA_INVALID_ID;
    uint32_t m_columns;  // the picture in macroblocks
    uint32_t m_rows;
    uint32_t m_frameNum = 0;
    uint32_t m_idrId = 0;
};

// Fills surfaces with one color the way Chromium clears the surfaces of a decoder: video processing with a context of no
// size scales a surface of 16x16 samples to the whole target.
class Cleaner {
   public:
    static constexpr uint8_t kColor[3] = {16, 128, 128};

    explicit Cleaner(VADisplay display) : m_display(display) {
        if (vaCreateConfig(display, VAProfileNone, VAEntrypointVideoProc, nullptr, 0, &m_config) != VA_STATUS_SUCCESS) {
            return;
        }
        VASurfaceAttrib usage = {};
        usage.type = VASurfaceAttribUsageHint;
        usage.flags = VA_SURFACE_ATTRIB_SETTABLE;
        usage.value.type = VAGenericValueTypeInteger;
        usage.value.value.i = VA_SURFACE_ATTRIB_USAGE_HINT_VPP_READ;
        VAImageFormat layout = {};
        layout.fourcc = VA_FOURCC_NV12;
        layout.byte_order = VA_LSB_FIRST;
        VAImage image = {};
        uint8_t* data = nullptr;
        if (Good(vaCreateContext(display, m_config, 0, 0, 0, nullptr, 0, &m_context), "vaCreateContext without a size") &&
            Good(vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, kSide, kSide, &m_color, 1, &usage, 1), "the color's surface") &&
            Good(vaCreateImage(display, &layout, kSide, kSide, &image), "vaCreateImage")) {
            ok = Good(vaMapBuffer(display, image.buf, reinterpret_cast<void**>(&data)), "vaMapBuffer");
            if (ok) {
                for (uint32_t y = 0; y < kSide; y++) {
                    memset(data + image.offsets[0] + y * image.pitches[0], kColor[0], kSide);
                    memset(data + image.offsets[1] + (y / 2) * image.pitches[1], kColor[1], kSide);
                }
                vaUnmapBuffer(display, image.buf);
                ok = Good(vaPutImage(display, m_color, image.image_id, 0, 0, kSide, kSide, 0, 0, kSide, kSide), "vaPutImage");
            }
            vaDestroyImage(display, image.image_id);
        }
    }
    ~Cleaner() {
        vaDestroySurfaces(m_display, &m_color, 1);
        vaDestroyContext(m_display, m_context);
        vaDestroyConfig(m_display, m_config);
    }
    Cleaner(const Cleaner&) = delete;
    Cleaner& operator=(const Cleaner&) = delete;

    VAStatus Clear(VASurfaceID target, uint32_t width, uint32_t height) {
        const VARectangle from = {0, 0, kSide, kSide};
        const VARectangle to = {0, 0, static_cast<uint16_t>(width), static_cast<uint16_t>(height)};
        VAProcPipelineParameterBuffer pipeline = {};
        pipeline.surface = m_color;
        pipeline.surface_region = &from;
        pipeline.output_region = &to;
        pipeline.output_background_color = 0xff000000;
        VABufferID buffer = VA_INVALID_ID;
        VAStatus status =
            vaCreateBuffer(m_display, m_context, VAProcPipelineParameterBufferType, sizeof(pipeline), 1, &pipeline, &buffer);
        if (status != VA_STATUS_SUCCESS) {
            return status;
        }
        if ((status = vaBeginPicture(m_display, m_context, target)) == VA_STATUS_SUCCESS) {
            status = vaRenderPicture(m_display, m_context, &buffer, 1);
            const VAStatus ended = vaEndPicture(m_display, m_context);
            status = (status == VA_STATUS_SUCCESS) ? ended : status;
        }
        vaDestroyBuffer(m_display, buffer);
        return (status == VA_STATUS_SUCCESS) ? vaSyncSurface(m_display, target) : status;
    }

    bool ok = false;

   private:
    static constexpr uint16_t kSide = 16;
    VADisplay m_display;
    VAConfigID m_config = VA_INVALID_ID;
    VAContextID m_context = VA_INVALID_ID;
    VASurfaceID m_color = VA_INVALID_SURFACE;
};

struct Size {
    uint32_t width;
    uint32_t height;
};

// Whether every sample of a surface is the expected one: expected(c, x, y), at positions of the component's plane.
bool Shows(VADisplay display, VASurfaceID surface, const Size& size,
           const std::function<uint8_t(uint32_t, uint32_t, uint32_t)>& expected, const std::string& what) {
    VAImageFormat layout = {};
    layout.fourcc = VA_FOURCC_NV12;
    layout.byte_order = VA_LSB_FIRST;
    VAImage image = {};
    uint8_t* data = nullptr;
    if (!Good(vaCreateImage(display, &layout, static_cast<int>(size.width), static_cast<int>(size.height), &image),
              what + ": vaCreateImage")) {
        return false;
    }
    bool same = false;
    if (Good(vaGetImage(display, surface, 0, 0, size.width, size.height, image.image_id), what + ": vaGetImage") &&
        Good(vaMapBuffer(display, image.buf, reinterpret_cast<void**>(&data)), what + ": vaMapBuffer")) {
        uint32_t wrong = 0;
        std::string first;
        for (uint32_t c = 0; c < 3; c++) {
            const uint32_t width = (c == 0) ? size.width : (size.width + 1) / 2;
            const uint32_t height = (c == 0) ? size.height : (size.height + 1) / 2;
            for (uint32_t y = 0; y < height; y++) {
                const uint8_t* const row = data + image.offsets[(c == 0) ? 0 : 1] + y * image.pitches[(c == 0) ? 0 : 1];
                for (uint32_t x = 0; x < width; x++) {
                    const uint8_t sample = (c == 0) ? row[x] : row[2 * x + (c - 1)];
                    if ((sample != expected(c, x, y)) && (wrong++ == 0)) {
                        first = "component " + std::to_string(c) + " at (" + std::to_string(x) + ", " + std::to_string(y) +
                                ") is " + std::to_string(sample) + ", not " + std::to_string(expected(c, x, y));
                    }
                }
            }
        }
        vaUnmapBuffer(display, image.buf);
        same = Check(wrong == 0, what + ": " + std::to_string(wrong) + " wrong samples, " + first);
    }
    vaDestroyImage(display, image.image_id);
    return same;
}

bool ShowsPicture(VADisplay display, VASurfaceID surface, const Size& size, uint32_t n, const std::string& what) {
    return Shows(
        display, surface, size, [n](uint32_t c, uint32_t x, uint32_t y) { return Sample(c, x, y, n); }, what);
}

// What a client says about a buffer it imports. Both objects are descriptors of the one buffer, unless a check says
// otherwise.
struct Description {
    uint32_t fourcc = VA_FOURCC_NV12;
    Size size = {};
    int objects[2] = {-1, -1};
    uint32_t bytes = 0;
    uint64_t modifier = 0;
    uint32_t offsets[2] = {};
    uint32_t pitches[2] = {};
};

// The ways a client describes it.
enum class Way { DrmPrime, ObjectPerPlane, OneObject, LayerPerPlane };
constexpr std::pair<Way, const char*> kWays[] = {{Way::DrmPrime, "DRM_PRIME"},
                                                 {Way::ObjectPerPlane, "DRM_PRIME_2 with an object for each plane"},
                                                 {Way::OneObject, "DRM_PRIME_2 with one object"},
                                                 {Way::LayerPerPlane, "DRM_PRIME_2 with a layer for each plane"}};

VAStatus Import(VADisplay display, Way way, const Description& description, VASurfaceID* surface) {
    VASurfaceAttribExternalBuffers linear = {};
    VADRMPRIMESurfaceDescriptor prime = {};
    uintptr_t handle = static_cast<uintptr_t>(description.objects[0]);
    const bool drmPrime = (way == Way::DrmPrime);
    if (drmPrime) {
        linear.pixel_format = description.fourcc;
        linear.width = description.size.width;
        linear.height = description.size.height;
        linear.data_size = description.bytes;
        linear.num_planes = 2;
        linear.buffers = &handle;
        linear.num_buffers = 1;
    } else {
        prime.fourcc = description.fourcc;
        prime.width = description.size.width;
        prime.height = description.size.height;
        prime.num_objects = (way == Way::ObjectPerPlane) ? 2 : 1;
        prime.num_layers = (way == Way::LayerPerPlane) ? 2 : 1;
    }
    for (uint32_t p = 0; p < 2; p++) {
        if (drmPrime) {
            linear.offsets[p] = description.offsets[p];
            linear.pitches[p] = description.pitches[p];
            continue;
        }
        if (p < prime.num_objects) {
            prime.objects[p].fd = description.objects[p];
            prime.objects[p].size = description.bytes;
            prime.objects[p].drm_format_modifier = description.modifier;
        }
        auto& layer = prime.layers[(way == Way::LayerPerPlane) ? p : 0];
        layer.drm_format = (way != Way::LayerPerPlane) ? description.fourcc : ((p == 0) ? kDrmR8 : kDrmGr88);
        const uint32_t plane = layer.num_planes++;
        layer.object_index[plane] = (way == Way::ObjectPerPlane) ? p : 0;
        layer.offset[plane] = description.offsets[p];
        layer.pitch[plane] = description.pitches[p];
    }
    VASurfaceAttrib attributes[2] = {};
    attributes[0].type = VASurfaceAttribMemoryType;
    attributes[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attributes[0].value.type = VAGenericValueTypeInteger;
    attributes[0].value.value.i = drmPrime ? VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME : VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    attributes[1].type = VASurfaceAttribExternalBufferDescriptor;
    attributes[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attributes[1].value.type = VAGenericValueTypePointer;
    attributes[1].value.value.p = drmPrime ? static_cast<void*>(&linear) : static_cast<void*>(&prime);
    *surface = VA_INVALID_SURFACE;
    return vaCreateSurfaces(display, (description.fourcc == VA_FOURCC_P010) ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420,
                            description.size.width, description.size.height, surface, 1, attributes, 2);
}

// Exports a surface as Chromium does: to read, with a layer for each plane. The caller closes the two descriptors.
VAStatus Export(VADisplay display, VASurfaceID surface, const Size& size, Description* description) {
    VADRMPRIMESurfaceDescriptor exported = {};
    const VAStatus status = vaExportSurfaceHandle(display, surface, VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2,
                                                  VA_EXPORT_SURFACE_READ_ONLY | VA_EXPORT_SURFACE_SEPARATE_LAYERS, &exported);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    Check((exported.num_objects == 1) && (exported.num_layers == 2) && (exported.layers[0].num_planes == 1) &&
              (exported.layers[1].num_planes == 1),
          "the export has one object and two layers of one plane");
    description->size = size;
    description->objects[0] = exported.objects[0].fd;
    description->objects[1] = dup(exported.objects[0].fd);
    description->bytes = exported.objects[0].size;
    description->modifier = exported.objects[0].drm_format_modifier;
    for (uint32_t p = 0; p < 2; p++) {
        description->offsets[p] = exported.layers[p].offset[0];
        description->pitches[p] = exported.layers[p].pitch[0];
    }
    return VA_STATUS_SUCCESS;
}

// More exports than the driver remembers without a surface.
constexpr uint32_t kManyTimes = 1500;

// Exports a surface of its own that often. Says how many different dma-bufs that gave.
void ExportAnother(VADisplay display, const std::string& name, uint32_t times) {
    const Size size = {64, 64};
    VASurfaceID surface = VA_INVALID_SURFACE;
    if (!Good(vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, size.width, size.height, &surface, 1, nullptr, 0),
              name + ": another surface")) {
        return;
    }
    std::set<ino_t> buffers;
    uint32_t exports = 0;
    while (exports < times) {
        Description description;
        if (!Good(Export(display, surface, size, &description), name + ": another surface's export")) {
            break;
        }
        exports++;
        struct stat status = {};
        if (fstat(description.objects[0], &status) == 0) {
            buffers.insert(status.st_ino);
        }
        close(description.objects[0]);
        close(description.objects[1]);
    }
    vaDestroySurfaces(display, &surface, 1);
    printf("%s: %u exports of another surface, %zu dma-bufs\n", name.c_str(), exports, buffers.size());
}

// Descriptions of an exported buffer that are wrong: none gives a surface. other is another exported buffer.
void CheckRefusals(VADisplay display, const Description& buffer, const Description& other, const std::string& name) {
    const struct {
        const char* what;
        std::function<void(Description*)> change;
        bool drmPrime;  // whether the DRM_PRIME descriptor can say it
    } wrong[] = {
        {"another pitch", [](Description* d) { d->pitches[0] += 256; }, true},
        {"another place of the chroma plane", [](Description* d) { d->offsets[1] += d->pitches[1]; }, true},
        {"more rows than the image has", [](Description* d) { d->size.height += 64; }, true},
        {"a format of the same size",
         [](Description* d) {
             d->fourcc = VA_FOURCC_P010;
             d->size.width /= 2;
         },
         true},
        {"a linear buffer", [](Description* d) { d->modifier = (d->modifier == 0) ? 1 : 0; }, false},
        {"the chroma plane of another buffer", [&other](Description* d) { d->objects[1] = other.objects[1]; }, false},
    };
    for (const auto& change : wrong) {
        for (const auto& way : kWays) {
            Description description = buffer;
            change.change(&description);
            const bool prime = (way.first == Way::DrmPrime);
            const bool twoObjects = (way.first == Way::ObjectPerPlane);
            if ((prime && !change.drmPrime) || ((description.objects[1] != buffer.objects[1]) && !twoObjects)) {
                continue;
            }
            VASurfaceID surface = VA_INVALID_SURFACE;
            const VAStatus status = Import(display, way.first, description, &surface);
            Check(status != VA_STATUS_SUCCESS, name + ", " + way.second + ": " + change.what + " is refused");
            if (status == VA_STATUS_SUCCESS) {
                vaDestroySurfaces(display, &surface, 1);
            }
        }
    }
}

// The sequence of the file comment at one size. False when the driver exports no dma-bufs.
bool CheckSize(VADisplay display, const Size& size, Cleaner& cleaner) {
    constexpr uint32_t kCount = std::size(kWays);
    constexpr uint32_t kSurfaces = kCount + 1;  // the last one's buffer is imported at the end only
    const int failures = g_failures;
    const std::string name = std::to_string(size.width) + "x" + std::to_string(size.height);
    VASurfaceID surfaces[kSurfaces];
    Description buffers[kSurfaces];
    if (!Good(vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, size.width, size.height, surfaces, kSurfaces, nullptr, 0),
              name + ": vaCreateSurfaces")) {
        return true;
    }
    {
        Decoder decoder(display, VAProfileH264Main, size.width, size.height);
        for (uint32_t i = 0; i < kSurfaces; i++) {
            const std::string what = name + ", picture " + std::to_string(i) + " of the first configuration";
            if (Good(decoder.DecodePattern(surfaces[i], i), what)) {
                ShowsPicture(display, surfaces[i], size, i, what);
            }
            const VAStatus status = Export(display, surfaces[i], size, &buffers[i]);
            if ((i == 0) && ((status == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE) || (status == VA_STATUS_ERROR_UNIMPLEMENTED))) {
                vaDestroySurfaces(display, surfaces, kSurfaces);
                return false;
            }
            Good(status, what + ": vaExportSurfaceHandle");
        }
    }
    const VASurfaceID kept = surfaces[kCount - 1];
    vaDestroySurfaces(display, surfaces, kCount - 1);
    ExportAnother(display, name, 1);

    VASurfaceID imports[kCount];
    for (uint32_t i = 0; i < kCount; i++) {
        const std::string what = name + ", " + kWays[i].second;
        if (Good(Import(display, kWays[i].first, buffers[i], &imports[i]), what)) {
            ShowsPicture(display, imports[i], size, i, what + ": the picture of its buffer");
        }
        if (cleaner.ok && Good(cleaner.Clear(imports[i], size.width, size.height), what + ": video processing into it")) {
            Shows(
                display, imports[i], size, [](uint32_t c, uint32_t, uint32_t) { return Cleaner::kColor[c]; }, what + ": cleared");
        }
    }
    uint32_t shown[kCount] = {};
    {
        Decoder decoder(display, VAProfileH264High, size.width, size.height);
        for (uint32_t i = 0; i < kCount; i++) {
            const std::string what = name + ", " + kWays[i].second + ": a picture decoded into it";
            shown[i] = 10 + i;
            if (Good(decoder.DecodePattern(imports[i], shown[i]), what)) {
                ShowsPicture(display, imports[i], size, shown[i], what);
            }
        }
        // Each import but the last becomes a copy of the one before it, the first of the last.
        for (uint32_t i = 0; i + 1 < kCount; i++) {
            const uint32_t from = (i + kCount - 1) % kCount;
            const std::string what = name + ", " + kWays[i].second + ": a copy of the import with " + kWays[from].second;
            shown[i] = shown[from];
            if (Good(decoder.DecodeCopy(imports[i], imports[from]), what)) {
                ShowsPicture(display, imports[i], size, shown[i], what);
            }
            if (i == 1) {
                break;  // two imports keep a picture of their own
            }
        }
    }
    ShowsPicture(display, kept, size, shown[kCount - 1], name + ", the surface that was exported, after decodes into its buffer");
    ExportAnother(display, name, kManyTimes);
    {
        const std::string what = name + ", DRM_PRIME: the first import of the surface that was only exported";
        VASurfaceID import = VA_INVALID_SURFACE;
        if (Good(Import(display, Way::DrmPrime, buffers[kCount], &import), what)) {
            ShowsPicture(display, import, size, kCount, what);
            vaDestroySurfaces(display, &import, 1);
        }
    }
    for (uint32_t i = 0; i < kCount; i++) {
        // Another way than before, and for one of them a client that does not know the modifier.
        const auto& way = kWays[(i + 1) % kCount];
        Description description = buffers[i];
        description.modifier = (way.first == Way::OneObject) ? kModifierUnknown : description.modifier;
        const std::string what = name + ", a second import, " + way.second;
        VASurfaceID again = VA_INVALID_SURFACE;
        if (Good(Import(display, way.first, description, &again), what)) {
            ShowsPicture(display, again, size, shown[i], what);
            vaDestroySurfaces(display, &again, 1);
        }
    }
    CheckRefusals(display, buffers[0], buffers[1], name);

    vaDestroySurfaces(display, imports, kCount);
    vaDestroySurfaces(display, &surfaces[kCount - 1], kSurfaces - (kCount - 1));
    for (const Description& buffer : buffers) {
        for (const int fd : buffer.objects) {
            if (fd >= 0) {
                close(fd);
            }
        }
    }
    printf("%s %s: %u buffers of modifier 0x%016llx, pitch %u\n", (g_failures == failures) ? "PASS" : "FAIL", name.c_str(),
           kSurfaces, static_cast<unsigned long long>(buffers[0].modifier), buffers[0].pitches[0]);
    return true;
}

bool Decodes(VADisplay display, VAProfile profile) {
    VAConfigID config = VA_INVALID_ID;
    if (vaCreateConfig(display, profile, VAEntrypointVLD, nullptr, 0, &config) != VA_STATUS_SUCCESS) {
        return false;
    }
    vaDestroyConfig(display, config);
    return true;
}

// The checks, or the reason not to run them.
const char* Run(VADisplay display) {
    if (!Decodes(display, VAProfileH264Main) || !Decodes(display, VAProfileH264High)) {
        return "no H.264 decoding";
    }
    Cleaner cleaner(display);
    if (!cleaner.ok) {
        printf("no video processing: the imports are not cleared\n");
    }
    constexpr Size kSizes[] = {{1280, 720}, {854, 478}, {853, 479}};
    for (const Size& size : kSizes) {
        if (!CheckSize(display, size, cleaner)) {
            return "the driver exports no dma-bufs";
        }
    }
    return nullptr;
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
        return kSkip;
    }
    const char* const skipped = Run(display);
    vaTerminate(display);
    close(fd);
    if (skipped) {
        printf("SKIP: %s\n", skipped);
        return kSkip;
    }
    printf("vkva-reimport: %s, %d failures\n", (g_failures == 0) ? "passed" : "failed", g_failures);
    return (g_failures == 0) ? 0 : 1;
}

#endif  // VA_API_SUPPORT
