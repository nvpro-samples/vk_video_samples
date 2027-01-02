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
 * vkva-vpp-core-test: video processing (VkVaVideoProc.h) with no libva and no device.
 *   1. The capture driver's entry points (VkVaCaptureDriver.cpp, built into the test): VAProfileNone offers
 *      VAEntrypointVideoProc; a processing configuration, RGB32 surfaces and a context are made; the
 *      processing queries answer no filters, refuse filter caps, and fill pipeline caps from a structure of
 *      garbage with the driver's own color standard arrays, refusing a decode context; RGBA images are one
 *      plane of 64-byte aligned rows; a picture renders and ends.
 *   2. VkVaProcPipelineSnapshot: the rectangles a pipeline buffer points at are copied, and the client's later
 *      changes do not reach the copy.
 *   3. VkVaTranslateProcPicture: the job of each accepted picture, and the status of each refused one, from a
 *      configuration of every surface layout and from one of the layouts of some RT formats alone.
 */

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_backend.h>
#include <va/va_backend_vpp.h>
#include <va/va_vpp.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "VkVaObjects.h"
#include "VkVaPixelLayout.h"
#include "VkVaVideoProc.h"

extern "C" VAStatus __vaDriverInit_1_0(VADriverContextP ctx);

namespace {

using namespace vk::video::vaapi;

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what.c_str());
        g_failures++;
    }
}

constexpr uint32_t kEveryYuvRtFormat = VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10 | VA_RT_FORMAT_YUV420_12 | VA_RT_FORMAT_YUV422 |
                                       VA_RT_FORMAT_YUV422_10 | VA_RT_FORMAT_YUV422_12 | VA_RT_FORMAT_YUV444 |
                                       VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV444_12;

// 1. Through the capture driver's entry points.
void CheckEntryPoints() {
    VADriverContext ctx = {};
    VADriverVTable vtable = {};
    VADriverVTableVPP vtableVpp = {};
    ctx.vtable = &vtable;
    ctx.vtable_vpp = &vtableVpp;
    if (__vaDriverInit_1_0(&ctx) != VA_STATUS_SUCCESS) {
        Check(false, "the capture driver initializes");
        return;
    }
    Check(vtableVpp.vaQueryVideoProcPipelineCaps != nullptr, "the processing vtable is filled");

    std::vector<VAEntrypoint> entrypoints(ctx.max_entrypoints);
    int count = 0;
    Check((vtable.vaQueryConfigEntrypoints(&ctx, VAProfileNone, entrypoints.data(), &count) == VA_STATUS_SUCCESS) && (count == 1) &&
              (entrypoints[0] == VAEntrypointVideoProc),
          "VAProfileNone offers VAEntrypointVideoProc");

    VAConfigAttrib rtFormat = {VAConfigAttribRTFormat, 0};
    Check(vtable.vaGetConfigAttributes(&ctx, VAProfileNone, VAEntrypointVideoProc, &rtFormat, 1) == VA_STATUS_SUCCESS,
          "vaGetConfigAttributes of the processing entry");
    Check(rtFormat.value == (kEveryYuvRtFormat | VA_RT_FORMAT_RGB32),
          "the processing entry's RT formats are 4:2:0, 4:2:2 and 4:4:4 at 8, 10 and 12 bits, and RGB32");

    VAConfigID config = VA_INVALID_ID;
    Check(vtable.vaCreateConfig(&ctx, VAProfileNone, VAEntrypointVideoProc, nullptr, 0, &config) == VA_STATUS_SUCCESS,
          "vaCreateConfig of the processing entry");
    unsigned int attributeCount = 0;
    vtable.vaQuerySurfaceAttributes(&ctx, config, nullptr, &attributeCount);
    std::vector<VASurfaceAttrib> attributes(attributeCount);
    vtable.vaQuerySurfaceAttributes(&ctx, config, attributes.data(), &attributeCount);
    std::vector<int32_t> pixelFormats;
    for (const VASurfaceAttrib& attribute : attributes) {
        if (attribute.type == VASurfaceAttribPixelFormat) {
            pixelFormats.push_back(attribute.value.value.i);
        }
    }
    Check(pixelFormats == std::vector<int32_t>{VA_FOURCC_NV12, VA_FOURCC_P010, VA_FOURCC_P012, VA_FOURCC_YUY2, VA_FOURCC_UYVY,
                                               VA_FOURCC_422H, VA_FOURCC_YV16, VA_FOURCC_P208, VA_FOURCC_Y210, VA_FOURCC_P210,
                                               VA_FOURCC_Y212, VA_FOURCC_444P, VA_FOURCC_XYUV, VA_FOURCC_AYUV, VA_FOURCC_Y410,
                                               VA_FOURCC_Y412, VA_FOURCC_RGBA, VA_FOURCC_RGBX, VA_FOURCC_BGRA, VA_FOURCC_BGRX},
          "the processing configuration's surfaces are every Y'CbCr layout, NV12 first, then RGBA, RGBX, BGRA and BGRX");

    VASurfaceAttrib rgbx = {};
    rgbx.type = VASurfaceAttribPixelFormat;
    rgbx.flags = VA_SURFACE_ATTRIB_SETTABLE;
    rgbx.value.type = VAGenericValueTypeInteger;
    rgbx.value.value.i = VA_FOURCC_RGBX;
    VASurfaceID surfaces[2] = {VA_INVALID_SURFACE, VA_INVALID_SURFACE};
    Check(vtable.vaCreateSurfaces2(&ctx, VA_RT_FORMAT_RGB32, 640, 360, &surfaces[0], 1, nullptr, 0) == VA_STATUS_SUCCESS,
          "an RGB32 surface");
    Check(vtable.vaCreateSurfaces2(&ctx, VA_RT_FORMAT_RGB32, 640, 360, &surfaces[1], 1, &rgbx, 1) == VA_STATUS_SUCCESS,
          "an RGBX surface");
    VASurfaceID nv12 = VA_INVALID_SURFACE;
    Check(vtable.vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 1920, 1080, &nv12, 1, nullptr, 0) == VA_STATUS_SUCCESS,
          "an NV12 surface");

    VAContextID context = VA_INVALID_ID;
    Check(vtable.vaCreateContext(&ctx, config, 640, 360, VA_PROGRESSIVE, nullptr, 0, &context) == VA_STATUS_SUCCESS,
          "a processing context");
    VAContextID sizeless = VA_INVALID_ID;
    Check(vtable.vaCreateContext(&ctx, config, 0, 0, VA_PROGRESSIVE, nullptr, 0, &sizeless) == VA_STATUS_SUCCESS,
          "a processing context created at 0x0, as Chromium creates it");
    vtable.vaDestroyContext(&ctx, sizeless);
    VAProcFilterType filters[4];
    unsigned int filterCount = 4;
    Check((vtableVpp.vaQueryVideoProcFilters(&ctx, context, filters, &filterCount) == VA_STATUS_SUCCESS) && (filterCount == 0),
          "vaQueryVideoProcFilters lists no filter");
    unsigned int capCount = 1;
    VAProcFilterCap cap = {};
    Check(vtableVpp.vaQueryVideoProcFilterCaps(&ctx, context, VAProcFilterNoiseReduction, &cap, &capCount) ==
              VA_STATUS_ERROR_UNSUPPORTED_FILTER,
          "vaQueryVideoProcFilterCaps refuses a filter");

    // FFmpeg passes a structure it never initialized.
    VAProcPipelineCaps caps;
    memset(&caps, 0xa5, sizeof(caps));
    VAProcColorStandardType* const garbage = caps.input_color_standards;
    Check(vtableVpp.vaQueryVideoProcPipelineCaps(&ctx, context, nullptr, 0, &caps) == VA_STATUS_SUCCESS,
          "vaQueryVideoProcPipelineCaps");
    Check((caps.input_color_standards != garbage) && (caps.num_input_color_standards == 6) &&
              (caps.output_color_standards != nullptr) && (caps.num_output_color_standards == 6),
          "the pipeline caps name the driver's six color standards");
    bool bt709 = false;
    for (uint32_t i = 0; (caps.input_color_standards != garbage) && (i < caps.num_input_color_standards); i++) {
        bt709 = bt709 || (caps.input_color_standards[i] == VAProcColorStandardBT709);
    }
    Check(bt709, "BT709 is an input color standard");
    Check((caps.rotation_flags == (1u << VA_ROTATION_NONE)) && (caps.mirror_flags == 0) && (caps.blend_flags == 0) &&
              (caps.num_forward_references == 0) && (caps.num_backward_references == 0) && (caps.num_additional_outputs == 0),
          "no rotation, mirroring, blending, references or additional outputs");
    Check((caps.min_input_width == 16) && (caps.max_input_width == 8192) && (caps.min_output_height == 16) &&
              (caps.max_output_height == 8192),
          "the picture sizes are 16 to the largest surface");
    VABufferID filterBuffer = 1;
    Check(vtableVpp.vaQueryVideoProcPipelineCaps(&ctx, context, &filterBuffer, 1, &caps) == VA_STATUS_ERROR_UNSUPPORTED_FILTER,
          "a filter buffer is refused");

    VAConfigID decodeConfig = VA_INVALID_ID;
    VAContextID decodeContext = VA_INVALID_ID;
    vtable.vaCreateConfig(&ctx, VAProfileH264High, VAEntrypointVLD, nullptr, 0, &decodeConfig);
    vtable.vaCreateContext(&ctx, decodeConfig, 640, 360, VA_PROGRESSIVE, nullptr, 0, &decodeContext);
    VAContextID sizelessDecode = VA_INVALID_ID;
    Check(vtable.vaCreateContext(&ctx, decodeConfig, 0, 0, VA_PROGRESSIVE, nullptr, 0, &sizelessDecode) ==
              VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED,
          "a decode context at 0x0 is refused");
    Check(vtableVpp.vaQueryVideoProcPipelineCaps(&ctx, decodeContext, nullptr, 0, &caps) == VA_STATUS_ERROR_INVALID_CONTEXT,
          "the pipeline caps of a decode context are refused");

    // vaQueryImageFormats lists RGBA and RGBX; an RGBA image is one plane.
    std::vector<VAImageFormat> formats(ctx.max_image_formats);
    int formatCount = 0;
    vtable.vaQueryImageFormats(&ctx, formats.data(), &formatCount);
    bool rgbaFormat = false;
    for (int i = 0; i < formatCount; i++) {
        rgbaFormat = rgbaFormat || ((formats[i].fourcc == VA_FOURCC_RGBA) && (formats[i].bits_per_pixel == 32) &&
                                    (formats[i].red_mask == 0x000000ff) && (formats[i].alpha_mask == 0xff000000));
    }
    Check(rgbaFormat, "vaQueryImageFormats lists RGBA, bytes in R, G, B, A order");
    bool bgrxFormat = false;
    for (int i = 0; i < formatCount; i++) {
        bgrxFormat = bgrxFormat ||
                     ((formats[i].fourcc == VA_FOURCC_BGRX) && (formats[i].depth == 24) && (formats[i].blue_mask == 0x000000ff) &&
                      (formats[i].red_mask == 0x00ff0000) && (formats[i].alpha_mask == 0));
    }
    Check(bgrxFormat, "vaQueryImageFormats lists BGRX, bytes in B, G, R order");
    VAImageFormat rgba = VkVaProcImageFormat(VA_FOURCC_RGBA);
    VAImage image = {};
    Check(vtable.vaCreateImage(&ctx, &rgba, 33, 7, &image) == VA_STATUS_SUCCESS, "an RGBA image");
    Check((image.num_planes == 1) && (image.pitches[0] == 192) && (image.offsets[0] == 0) && (image.data_size == 192 * 7),
          "an RGBA image is one plane of 64-byte aligned rows");
    vtable.vaDestroyImage(&ctx, image.image_id);

    // A picture renders and ends (the capture driver processes nothing).
    VARectangle region = {0, 0, 1920, 1080};
    VAProcPipelineParameterBuffer pipeline = {};
    pipeline.surface = nv12;
    pipeline.surface_region = &region;
    VABufferID buffer = VA_INVALID_ID;
    Check(vtable.vaCreateBuffer(&ctx, context, VAProcPipelineParameterBufferType, sizeof(pipeline), 1, &pipeline, &buffer) ==
              VA_STATUS_SUCCESS,
          "a pipeline buffer");
    Check((vtable.vaBeginPicture(&ctx, context, surfaces[0]) == VA_STATUS_SUCCESS) &&
              (vtable.vaRenderPicture(&ctx, context, &buffer, 1) == VA_STATUS_SUCCESS) &&
              (vtable.vaEndPicture(&ctx, context) == VA_STATUS_SUCCESS),
          "a processing picture");
    vtable.vaTerminate(&ctx);
}

// A buffer of a pipeline structure.
std::shared_ptr<VkVaBuffer> PipelineBuffer(const VAProcPipelineParameterBuffer& pipeline) {
    auto buffer = std::make_shared<VkVaBuffer>();
    buffer->type = VAProcPipelineParameterBufferType;
    buffer->elementSize = sizeof(pipeline);
    buffer->numElements = 1;
    buffer->data.resize(sizeof(pipeline));
    memcpy(buffer->data.data(), &pipeline, sizeof(pipeline));
    return buffer;
}

// 2. The snapshot.
void CheckSnapshot() {
    VARectangle source = {2, 4, 100, 50};
    VARectangle output = {0, 0, 64, 32};
    VAProcPipelineParameterBuffer pipeline = {};
    pipeline.surface_region = &source;
    pipeline.output_region = &output;
    const std::shared_ptr<VkVaBuffer> buffer = PipelineBuffer(pipeline);
    std::shared_ptr<VkVaBuffer> snapshot;
    Check((VkVaProcPipelineSnapshot(*buffer, &snapshot) == VA_STATUS_SUCCESS) && snapshot, "a snapshot of a pipeline buffer");
    if (!snapshot) {
        return;
    }
    source = {8, 8, 8, 8};
    output = {0, 0, 8, 8};
    VAProcPipelineParameterBuffer copied;
    memcpy(&copied, snapshot->data.data(), sizeof(copied));
    const uint8_t* begin = snapshot->data.data();
    const uint8_t* end = begin + snapshot->data.size();
    Check((reinterpret_cast<const uint8_t*>(copied.surface_region) >= begin) &&
              (reinterpret_cast<const uint8_t*>(copied.output_region) + sizeof(VARectangle) <= end),
          "the snapshot's rectangles are its own");
    Check((copied.surface_region->x == 2) && (copied.surface_region->width == 100) && (copied.output_region->width == 64),
          "the client's later changes do not reach the snapshot");
    Check((snapshot->Size() == snapshot->data.size()) && (snapshot->numElements == 1), "the snapshot is one element");

    std::shared_ptr<VkVaBuffer> none;
    pipeline.surface_region = nullptr;
    pipeline.output_region = nullptr;
    Check((VkVaProcPipelineSnapshot(*PipelineBuffer(pipeline), &none) == VA_STATUS_SUCCESS) && none,
          "a snapshot of a pipeline buffer with no rectangles");
    auto other = PipelineBuffer(pipeline);
    other->type = VASliceDataBufferType;
    none = nullptr;
    Check((VkVaProcPipelineSnapshot(*other, &none) == VA_STATUS_SUCCESS) && !none, "no snapshot of another buffer type");
    auto shortBuffer = PipelineBuffer(pipeline);
    shortBuffer->elementSize = 8;
    Check((VkVaProcPipelineSnapshot(*shortBuffer, &none) == VA_STATUS_SUCCESS) && !none, "no snapshot of a short buffer");
}

// 3. The translator.
constexpr VASurfaceID kNv12 = 0x30000001;
constexpr VASurfaceID kP010 = 0x30000002;
constexpr VASurfaceID kRgba = 0x30000003;
constexpr VASurfaceID kRgbx = 0x30000004;
constexpr VASurfaceID kP012 = 0x30000005;
constexpr VASurfaceID kNv12Small = 0x30000006;
constexpr VASurfaceID kBgra = 0x30000007;
constexpr VASurfaceID kYuy2 = 0x30000008;
constexpr VASurfaceID kY210 = 0x30000009;
constexpr VASurfaceID k444p = 0x3000000a;
constexpr VASurfaceID kY410 = 0x3000000b;
constexpr VASurfaceID kY412 = 0x3000000c;

bool SurfaceInfo(VASurfaceID id, VkVaProcSurfaceInfo* info) {
    static const std::map<VASurfaceID, VkVaProcSurfaceInfo> surfaces = {
        {kNv12, {VA_FOURCC_NV12, 1920, 1080}}, {kP010, {VA_FOURCC_P010, 1920, 1080}}, {kRgba, {VA_FOURCC_RGBA, 1280, 720}},
        {kRgbx, {VA_FOURCC_RGBX, 1280, 720}},  {kP012, {VA_FOURCC_P012, 1920, 1080}}, {kNv12Small, {VA_FOURCC_NV12, 640, 360}},
        {kBgra, {VA_FOURCC_BGRA, 1280, 720}},  {kYuy2, {VA_FOURCC_YUY2, 1920, 1080}}, {kY210, {VA_FOURCC_Y210, 1920, 1080}},
        {k444p, {VA_FOURCC_444P, 1920, 1080}}, {kY410, {VA_FOURCC_Y410, 1920, 1080}}, {kY412, {VA_FOURCC_Y412, 1920, 1080}},
    };
    const auto found = surfaces.find(id);
    if (found == surfaces.end()) {
        return false;
    }
    *info = found->second;
    return true;
}

// The processing configuration of a device whose surfaces have every layout.
const VkVaProfileCaps& EveryLayout() {
    static const VkVaProfileCaps caps = VkVaVideoProcProfileCaps(kEveryYuvRtFormat, true, 8192, 8192);
    return caps;
}

VAStatus Translate(const VAProcPipelineParameterBuffer& pipeline, VASurfaceID target, VkVaProcJob* job,
                   const VkVaProfileCaps& caps = EveryLayout()) {
    VkVaPicture picture;
    picture.target = target;
    std::shared_ptr<VkVaBuffer> snapshot;
    VkVaProcPipelineSnapshot(*PipelineBuffer(pipeline), &snapshot);
    picture.buffers.push_back(snapshot);
    std::string why;
    return VkVaTranslateProcPicture(picture, caps, SurfaceInfo, job, &why);
}

VAProcPipelineParameterBuffer Pipeline(VASurfaceID input) {
    VAProcPipelineParameterBuffer pipeline = {};
    pipeline.surface = input;
    pipeline.filter_flags = VA_FRAME_PICTURE;
    return pipeline;
}

void CheckTranslation() {
    VkVaProcJob job;
    // The whole input into the whole target, as FFmpeg's scale_vaapi sends with no crop: BT.601, limited.
    Check(Translate(Pipeline(kNv12), kNv12Small, &job) == VA_STATUS_SUCCESS, "NV12 1920x1080 to NV12 640x360");
    Check((job.input.region.width == 1920) && (job.input.region.height == 1080) && (job.output.region.width == 640) &&
              (job.output.region.height == 360),
          "no rectangles: the whole surfaces");
    Check((job.input.matrix == VkVaProcMatrix::BT601) && (job.output.matrix == VkVaProcMatrix::BT601) && !job.input.fullRange &&
              !job.output.fullRange,
          "VAProcColorStandardNone and an unknown range: BT.601, limited");
    Check((job.input.fourcc == VA_FOURCC_NV12) && (job.output.surface == kNv12Small), "the job's surfaces");

    // A crop, and BT.709 on one side of a Y'CbCr copy.
    VARectangle crop = {2, 4, 100, 50};
    VAProcPipelineParameterBuffer pipeline = Pipeline(kNv12);
    pipeline.surface_region = &crop;
    pipeline.surface_color_standard = VAProcColorStandardBT709;
    Check(Translate(pipeline, kP010, &job) == VA_STATUS_SUCCESS, "a crop of NV12 into P010");
    Check((job.input.region.x == 2) && (job.input.region.y == 4) && (job.input.region.width == 100), "the crop is the source");
    Check((job.input.matrix == VkVaProcMatrix::BT709) && (job.output.matrix == VkVaProcMatrix::BT709),
          "an unspecified side of a Y'CbCr copy takes the other side's matrix");
    // A source rectangle starts on a chroma sample of its layout.
    VARectangle oddColumn = {1, 4, 100, 50};
    VARectangle oddRow = {2, 3, 100, 50};
    const struct {
        VASurfaceID surface;
        const char* layout;
        bool column;  // an odd column starts a chroma sample
        bool row;
    } offsets[] = {{kNv12, "NV12", false, false}, {kP010, "P010", false, false}, {kP012, "P012", false, false},
                   {kYuy2, "YUY2", false, true},  {kY210, "Y210", false, true},  {k444p, "444P", true, true},
                   {kY410, "Y410", true, true},   {kY412, "Y412", true, true},   {kRgba, "RGBA", true, true}};
    for (const auto& offset : offsets) {
        VAProcPipelineParameterBuffer part = Pipeline(offset.surface);
        part.surface_region = &oddColumn;
        Check(Translate(part, kNv12, &job) == (offset.column ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_PARAMETER),
              std::string("a source rectangle from an odd column of ") + offset.layout);
        part.surface_region = &oddRow;
        Check(Translate(part, kNv12, &job) == (offset.row ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_PARAMETER),
              std::string("a source rectangle from an odd row of ") + offset.layout);
    }
    VARectangle outside = {1800, 0, 200, 50};
    pipeline.surface_region = &outside;
    Check(Translate(pipeline, kP010, &job) == VA_STATUS_ERROR_INVALID_PARAMETER, "a source outside the surface is refused");

    // Y'CbCr to RGB: the full range Y'CbCr side and the RGB side.
    pipeline = Pipeline(kP010);
    pipeline.surface_color_standard = VAProcColorStandardBT709;
    pipeline.input_color_properties.color_range = VA_SOURCE_RANGE_FULL;
    pipeline.output_color_standard = VAProcColorStandardSRGB;
    Check(Translate(pipeline, kRgba, &job) == VA_STATUS_SUCCESS, "P010 to RGBA");
    Check((job.input.matrix == VkVaProcMatrix::BT709) && job.input.fullRange &&
              (job.output.matrix == VkVaProcMatrix::Unspecified) && job.output.fullRange,
          "BT.709 full range in, RGB out");
    // RGB to Y'CbCr: an explicit BT.2020 matrix.
    pipeline = Pipeline(kRgbx);
    pipeline.output_color_standard = VAProcColorStandardExplicit;
    pipeline.output_color_properties.matrix_coefficients = 9;
    Check((Translate(pipeline, kNv12, &job) == VA_STATUS_SUCCESS) && (job.output.matrix == VkVaProcMatrix::BT2020),
          "RGBX to NV12 with matrix_coefficients 9: BT.2020");
    pipeline.output_color_properties.matrix_coefficients = 2;
    Check(Translate(pipeline, kNv12, &job) == VA_STATUS_ERROR_UNIMPLEMENTED, "matrix_coefficients 2 is refused");
    pipeline.output_color_standard = VAProcColorStandardSRGB;
    Check(Translate(pipeline, kNv12, &job) == VA_STATUS_ERROR_UNIMPLEMENTED, "SRGB on a Y'CbCr side is refused");
    pipeline = Pipeline(kRgba);
    Check(Translate(pipeline, kRgbx, &job) == VA_STATUS_ERROR_UNIMPLEMENTED, "RGB to RGB is refused");
    pipeline = Pipeline(kBgra);
    Check((Translate(pipeline, kNv12, &job) == VA_STATUS_SUCCESS) && (job.input.fourcc == VA_FOURCC_BGRA) &&
              (job.output.matrix == VkVaProcMatrix::BT601),
          "BGRA to NV12");

    // 4:2:2 and 4:4:4 on either side.
    pipeline = Pipeline(kY410);
    pipeline.surface_color_standard = VAProcColorStandardBT709;
    Check((Translate(pipeline, kP010, &job) == VA_STATUS_SUCCESS) && (job.input.fourcc == VA_FOURCC_Y410) &&
              (job.input.matrix == VkVaProcMatrix::BT709) && (job.output.matrix == VkVaProcMatrix::BT709),
          "Y410 to P010");
    Check((Translate(pipeline, kRgba, &job) == VA_STATUS_SUCCESS) && (job.output.matrix == VkVaProcMatrix::Unspecified) &&
              job.output.fullRange,
          "Y410 to RGBA");
    Check(Translate(Pipeline(kYuy2), kNv12Small, &job) == VA_STATUS_SUCCESS, "YUY2 to NV12");
    Check(Translate(Pipeline(kNv12), k444p, &job) == VA_STATUS_SUCCESS, "NV12 to 444P");
    Check((Translate(Pipeline(kBgra), kY210, &job) == VA_STATUS_SUCCESS) && (job.output.matrix == VkVaProcMatrix::BT601),
          "BGRA to Y210");
    Check(Translate(Pipeline(kY412), kP012, &job) == VA_STATUS_SUCCESS, "Y412 to P012");

    // A Y'CbCr copy keeps its matrix and range.
    pipeline = Pipeline(kNv12);
    pipeline.surface_color_standard = VAProcColorStandardBT601;
    pipeline.output_color_standard = VAProcColorStandardBT709;
    Check(Translate(pipeline, kNv12Small, &job) == VA_STATUS_ERROR_UNIMPLEMENTED, "a Y'CbCr copy from BT.601 to BT.709 is refused");
    pipeline.output_color_standard = VAProcColorStandardSMPTE170M;
    Check(Translate(pipeline, kNv12Small, &job) == VA_STATUS_SUCCESS, "BT.601 and SMPTE 170M are one matrix");
    pipeline.output_color_properties.color_range = VA_SOURCE_RANGE_FULL;
    Check(Translate(pipeline, kNv12Small, &job) == VA_STATUS_ERROR_UNIMPLEMENTED, "a Y'CbCr copy to another range is refused");

    // The output rectangle starts at (0, 0) and lies in the target.
    pipeline = Pipeline(kNv12);
    VARectangle part = {0, 0, 320, 180};
    pipeline.output_region = &part;
    Check((Translate(pipeline, kNv12Small, &job) == VA_STATUS_SUCCESS) && (job.output.region.width == 320),
          "an output rectangle at (0, 0)");
    VARectangle shifted = {16, 0, 320, 180};
    pipeline.output_region = &shifted;
    Check(Translate(pipeline, kNv12Small, &job) == VA_STATUS_ERROR_INVALID_PARAMETER, "an output rectangle off (0, 0) is refused");
    VARectangle large = {0, 0, 641, 180};
    pipeline.output_region = &large;
    Check(Translate(pipeline, kNv12Small, &job) == VA_STATUS_ERROR_INVALID_PARAMETER,
          "an output rectangle outside the target is refused");

    // What the pipeline does not do.
    pipeline = Pipeline(kNv12);
    VABufferID filter = 7;
    pipeline.filters = &filter;
    pipeline.num_filters = 1;
    Check(Translate(pipeline, kNv12Small, &job) == VA_STATUS_ERROR_UNSUPPORTED_FILTER, "a filter is refused");
    pipeline = Pipeline(kNv12);
    pipeline.rotation_state = VA_ROTATION_90;
    Check(Translate(pipeline, kNv12Small, &job) == VA_STATUS_ERROR_UNIMPLEMENTED, "rotation is refused");
    pipeline = Pipeline(kNv12);
    pipeline.mirror_state = VA_MIRROR_HORIZONTAL;
    Check(Translate(pipeline, kNv12Small, &job) == VA_STATUS_ERROR_UNIMPLEMENTED, "mirroring is refused");
    pipeline = Pipeline(kNv12);
    VABlendState blend = {};
    pipeline.blend_state = &blend;
    Check(Translate(pipeline, kNv12Small, &job) == VA_STATUS_ERROR_UNIMPLEMENTED, "blending is refused");
    pipeline = Pipeline(kNv12);
    pipeline.filter_flags = VA_TOP_FIELD;
    Check(Translate(pipeline, kNv12Small, &job) == VA_STATUS_ERROR_UNIMPLEMENTED, "a field is refused");
    pipeline = Pipeline(kNv12);
    VASurfaceID reference = kNv12;
    pipeline.forward_references = &reference;
    pipeline.num_forward_references = 1;
    Check(Translate(pipeline, kNv12Small, &job) == VA_STATUS_ERROR_UNIMPLEMENTED, "a reference is refused");
    pipeline = Pipeline(kNv12);
    pipeline.additional_outputs = &reference;
    pipeline.num_additional_outputs = 1;
    Check(Translate(pipeline, kNv12Small, &job) == VA_STATUS_ERROR_UNIMPLEMENTED, "an additional output is refused");

    // Surfaces.
    Check(Translate(Pipeline(0x30000099), kNv12Small, &job) == VA_STATUS_ERROR_INVALID_SURFACE, "an unknown input is refused");
    // A device without the processing images of a format does not list its layouts, and they are refused on either side.
    const VkVaProfileCaps some = VkVaVideoProcProfileCaps(VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV444, false, 4096, 2304);
    const std::vector<std::pair<uint32_t, uint32_t>> someLayouts = {
        {VA_RT_FORMAT_YUV420, VA_FOURCC_NV12}, {VA_RT_FORMAT_YUV444, VA_FOURCC_444P}, {VA_RT_FORMAT_YUV444, VA_FOURCC_XYUV},
        {VA_RT_FORMAT_YUV444, VA_FOURCC_AYUV}, {VA_RT_FORMAT_RGB32, VA_FOURCC_RGBA},  {VA_RT_FORMAT_RGB32, VA_FOURCC_RGBX}};
    Check((some.fourccs == someLayouts) && (some.rtFormats == (VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV444 | VA_RT_FORMAT_RGB32)) &&
              (some.maxWidth == 4096) && (some.maxHeight == 2304),
          "the configuration of 8-bit 4:2:0 and 4:4:4 without BGRA");
    Check(Translate(Pipeline(k444p), kNv12Small, &job, some) == VA_STATUS_SUCCESS, "a 444P input of that configuration");
    Check(Translate(Pipeline(kP012), kNv12Small, &job, some) == VA_STATUS_ERROR_INVALID_IMAGE_FORMAT,
          "a P012 input is refused without its RT format");
    Check(Translate(Pipeline(kNv12), kY410, &job, some) == VA_STATUS_ERROR_INVALID_IMAGE_FORMAT,
          "a Y410 output is refused without its RT format");
    Check(Translate(Pipeline(kBgra), kNv12Small, &job, some) == VA_STATUS_ERROR_INVALID_IMAGE_FORMAT,
          "a BGRA input is refused without BGRA");

    // The buffers of a picture.
    VkVaPicture picture;
    picture.target = kNv12Small;
    std::string why;
    Check(VkVaTranslateProcPicture(picture, EveryLayout(), SurfaceInfo, &job, &why) == VA_STATUS_ERROR_INVALID_PARAMETER,
          "a picture with no pipeline buffer is refused");
    picture.buffers = {PipelineBuffer(Pipeline(kNv12)), PipelineBuffer(Pipeline(kNv12))};
    Check(VkVaTranslateProcPicture(picture, EveryLayout(), SurfaceInfo, &job, &why) == VA_STATUS_ERROR_INVALID_PARAMETER,
          "a picture with two pipeline buffers is refused");
    picture.buffers = {PipelineBuffer(Pipeline(kNv12))};
    picture.buffers[0]->type = VAProcFilterParameterBufferType;
    Check(VkVaTranslateProcPicture(picture, EveryLayout(), SurfaceInfo, &job, &why) == VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE,
          "a picture with a filter buffer is refused");
}

}  // namespace

int main() {
    CheckEntryPoints();
    CheckSnapshot();
    CheckTranslation();
    if (g_failures != 0) {
        fprintf(stderr, "vkva-vpp-core-test: %d failures\n", g_failures);
        return 1;
    }
    printf("vkva-vpp-core-test: passed\n");
    return 0;
}

#endif  // VA_API_SUPPORT
