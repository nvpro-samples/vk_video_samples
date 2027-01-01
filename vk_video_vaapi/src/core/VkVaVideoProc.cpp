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

#include "VkVaVideoProc.h"

#include "VkVaEnumBits.h"
#include "VkVaPixelLayout.h"
#include "VkVaVideoFormat.h"

#include <algorithm>
#include <cstring>
#include <new>

namespace vk {
namespace video {
namespace vaapi {

namespace {

// The color standards both sides of a picture take. Explicit is not listed: FFmpeg then sends the standard
// that matches a frame's properties, or None.
VAProcColorStandardType g_colorStandards[] = {
    VAProcColorStandardBT601,   VAProcColorStandardBT709,  VAProcColorStandardSMPTE170M,
    VAProcColorStandardBT470BG, VAProcColorStandardBT2020, VAProcColorStandardSRGB,
};

constexpr uint32_t kMinPictureSize = 16;

bool IsRgbFourcc(uint32_t fourcc) {
    return (fourcc == VA_FOURCC_RGBA) || (fourcc == VA_FOURCC_RGBX) || (fourcc == VA_FOURCC_BGRA) || (fourcc == VA_FOURCC_BGRX);
}

// Whether the configuration lists the surface layout.
bool Takes(const VkVaProfileCaps& caps, uint32_t fourcc) {
    return std::any_of(caps.fourccs.begin(), caps.fourccs.end(), [fourcc](const auto& layout) { return layout.second == fourcc; });
}

// Whether a rectangle that starts at (x, y) starts on a chroma sample of the layout: in an even column of 4:2:0 and
// 4:2:2, and in an even row of 4:2:0.
bool OnChromaSample(const VkVaPixelLayout& layout, uint32_t x, uint32_t y) {
    return ((x & ((1u << layout.chromaShiftX) - 1)) == 0) && ((y & ((1u << layout.chromaShiftY) - 1)) == 0);
}

// The matrix a color standard names for a Y'CbCr side, Unspecified for VAProcColorStandardNone (the caller
// chooses), and false for a standard the pipeline does not take.
bool MatrixOf(uint32_t standard, const VAProcColorProperties& properties, VkVaProcMatrix* matrix) {
    switch (standard) {
        case VAProcColorStandardNone:
            *matrix = VkVaProcMatrix::Unspecified;
            return true;
        case VAProcColorStandardBT601:
        case VAProcColorStandardBT470M:
        case VAProcColorStandardBT470BG:
        case VAProcColorStandardSMPTE170M:
        case VAProcColorStandardXVYCC601:
            *matrix = VkVaProcMatrix::BT601;
            return true;
        case VAProcColorStandardBT709:
        case VAProcColorStandardXVYCC709:
            *matrix = VkVaProcMatrix::BT709;
            return true;
        case VAProcColorStandardBT2020:
            *matrix = VkVaProcMatrix::BT2020;
            return true;
        case VAProcColorStandardExplicit:
            // ITU-T H.273 matrix_coefficients.
            switch (properties.matrix_coefficients) {
                case 1:
                    *matrix = VkVaProcMatrix::BT709;
                    return true;
                case 5:
                case 6:
                    *matrix = VkVaProcMatrix::BT601;
                    return true;
                case 9:
                case 10:
                    *matrix = VkVaProcMatrix::BT2020;
                    return true;
                default:
                    return false;
            }
        default:
            return false;
    }
}

bool Inside(const VARectangle& region, uint32_t width, uint32_t height) {
    return (region.x >= 0) && (region.y >= 0) && (region.width > 0) && (region.height > 0) &&
           (static_cast<uint32_t>(region.x) + region.width <= width) && (static_cast<uint32_t>(region.y) + region.height <= height);
}

}  // namespace

VkVaProfileCaps VkVaVideoProcProfileCaps(uint32_t yuvRtFormats, bool bgra, uint32_t maxWidth, uint32_t maxHeight) {
    VkVaProfileCaps caps;
    caps.profile = VAProfileNone;
    caps.entrypoint = VAEntrypointVideoProc;
    caps.minWidth = kMinPictureSize;
    caps.minHeight = kMinPictureSize;
    caps.maxWidth = maxWidth;
    caps.maxHeight = maxHeight;
    for (const VkVaVideoFormat& video : kVkVaVideoFormats) {
        if (yuvRtFormats & video.rtFormat) {
            caps.rtFormats |= video.rtFormat;
            for (const uint32_t fourcc : VkVaSurfaceFourccs(video.rtFormat)) {
                caps.fourccs.emplace_back(video.rtFormat, fourcc);
            }
        }
    }
    caps.rtFormats |= VA_RT_FORMAT_RGB32;
    caps.fourccs.emplace_back(VA_RT_FORMAT_RGB32, VA_FOURCC_RGBA);
    caps.fourccs.emplace_back(VA_RT_FORMAT_RGB32, VA_FOURCC_RGBX);
    if (bgra) {
        caps.fourccs.emplace_back(VA_RT_FORMAT_RGB32, VA_FOURCC_BGRA);
        caps.fourccs.emplace_back(VA_RT_FORMAT_RGB32, VA_FOURCC_BGRX);
    }
    return caps;
}

VAImageFormat VkVaProcImageFormat(uint32_t fourcc) {
    VAImageFormat format = {};
    format.fourcc = fourcc;
    format.byte_order = VA_LSB_FIRST;
    format.bits_per_pixel = 32;
    const bool alpha = (fourcc == VA_FOURCC_RGBA) || (fourcc == VA_FOURCC_BGRA);
    const bool bgr = (fourcc == VA_FOURCC_BGRA) || (fourcc == VA_FOURCC_BGRX);
    format.depth = alpha ? 32 : 24;
    format.red_mask = bgr ? 0x00ff0000 : 0x000000ff;
    format.green_mask = 0x0000ff00;
    format.blue_mask = bgr ? 0x000000ff : 0x00ff0000;
    format.alpha_mask = alpha ? 0xff000000 : 0;
    return format;
}

VAStatus VkVaProcPipelineSnapshot(const VkVaBuffer& buffer, std::shared_ptr<VkVaBuffer>* snapshot) {
    const size_t header = sizeof(VAProcPipelineParameterBuffer);
    if ((buffer.type != VAProcPipelineParameterBufferType) || (buffer.Size() < header) || (buffer.data.size() < header)) {
        return VA_STATUS_SUCCESS;
    }
    VAProcPipelineParameterBuffer pipeline;
    memcpy(&pipeline, buffer.data.data(), header);
    auto copy = std::make_shared<VkVaBuffer>();
    copy->type = buffer.type;
    copy->context = buffer.context;
    try {
        copy->data.resize(header + 2 * sizeof(VARectangle));
    } catch (const std::bad_alloc&) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    VARectangle* regions = reinterpret_cast<VARectangle*>(copy->data.data() + header);
    if (pipeline.surface_region != nullptr) {
        regions[0] = *pipeline.surface_region;
        pipeline.surface_region = &regions[0];
    }
    if (pipeline.output_region != nullptr) {
        regions[1] = *pipeline.output_region;
        pipeline.output_region = &regions[1];
    }
    memcpy(copy->data.data(), &pipeline, header);
    copy->elementSize = static_cast<uint32_t>(copy->data.size());
    copy->numElements = 1;
    *snapshot = std::move(copy);
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaTranslateProcPicture(const VkVaPicture& picture, const VkVaProfileCaps& caps,
                                  const std::function<bool(VASurfaceID, VkVaProcSurfaceInfo*)>& surfaceInfo, VkVaProcJob* job,
                                  std::string* why) {
    const VkVaBuffer* pipelineBuffer = nullptr;
    for (const std::shared_ptr<VkVaBuffer>& buffer : picture.buffers) {
        if (buffer->type != VAProcPipelineParameterBufferType) {
            *why = "a buffer of type " + std::to_string(static_cast<int>(buffer->type)) + " in a processing picture";
            return VA_STATUS_ERROR_UNSUPPORTED_BUFFERTYPE;
        }
        if (pipelineBuffer != nullptr) {
            *why = "more than one pipeline buffer";
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        pipelineBuffer = buffer.get();
    }
    if ((pipelineBuffer == nullptr) || (pipelineBuffer->Size() < sizeof(VAProcPipelineParameterBuffer)) ||
        (pipelineBuffer->data.size() < sizeof(VAProcPipelineParameterBuffer))) {
        *why = "no pipeline buffer";
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    VAProcPipelineParameterBuffer pipeline;
    memcpy(&pipeline, pipelineBuffer->data.data(), sizeof(pipeline));

    if (pipeline.num_filters != 0) {
        *why = "filters, which the driver has none of";
        return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
    }
    if ((pipeline.num_forward_references != 0) || (pipeline.num_backward_references != 0)) {
        *why = "reference pictures";
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    if (pipeline.num_additional_outputs != 0) {
        *why = "additional outputs";
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    if ((pipeline.rotation_state != VA_ROTATION_NONE) || (pipeline.mirror_state != VA_MIRROR_NONE)) {
        *why = "rotation or mirroring";
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    if (pipeline.blend_state != nullptr) {
        *why = "blending";
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    if ((pipeline.filter_flags & (VA_TOP_FIELD | VA_BOTTOM_FIELD)) != 0) {
        *why = "a field";
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }

    VkVaProcSurfaceInfo input;
    VkVaProcSurfaceInfo output;
    if (!surfaceInfo(pipeline.surface, &input) || !surfaceInfo(picture.target, &output)) {
        *why = "an input or target that names no surface";
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (!Takes(caps, input.fourcc) || !Takes(caps, output.fourcc)) {
        *why = "a surface layout the configuration does not list";
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    }
    job->input.surface = pipeline.surface;
    job->input.fourcc = input.fourcc;
    job->output.surface = picture.target;
    job->output.fourcc = output.fourcc;
    job->input.region = (pipeline.surface_region != nullptr)
                            ? *pipeline.surface_region
                            : VARectangle{0, 0, static_cast<uint16_t>(input.width), static_cast<uint16_t>(input.height)};
    job->output.region = (pipeline.output_region != nullptr)
                             ? *pipeline.output_region
                             : VARectangle{0, 0, static_cast<uint16_t>(output.width), static_cast<uint16_t>(output.height)};
    if (!Inside(job->input.region, input.width, input.height) || !Inside(job->output.region, output.width, output.height)) {
        *why = "a rectangle outside its surface";
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if ((job->output.region.x != 0) || (job->output.region.y != 0)) {
        *why = "an output rectangle that does not start at (0, 0)";
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }

    const bool rgbIn = IsRgbFourcc(input.fourcc);
    const bool rgbOut = IsRgbFourcc(output.fourcc);
    if (rgbIn && rgbOut) {
        *why = "RGB to RGB";
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    const VkVaPixelLayout* inputLayout = VkVaFindPixelLayout(input.fourcc);
    if (!inputLayout ||
        !OnChromaSample(*inputLayout, static_cast<uint32_t>(job->input.region.x), static_cast<uint32_t>(job->input.region.y))) {
        *why = "a Y'CbCr source rectangle that starts between chroma samples";
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    VkVaProcMatrix inMatrix = VkVaProcMatrix::Unspecified;
    VkVaProcMatrix outMatrix = VkVaProcMatrix::Unspecified;
    if ((!rgbIn && !MatrixOf(VkVaEnumBits(pipeline.surface_color_standard), pipeline.input_color_properties, &inMatrix)) ||
        (!rgbOut && !MatrixOf(VkVaEnumBits(pipeline.output_color_standard), pipeline.output_color_properties, &outMatrix))) {
        *why = "a color standard the pipeline does not take";
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    // Unspecified: the other side's matrix for a Y'CbCr copy, else BT.601, swscale's default.
    if (!rgbIn && !rgbOut) {
        if (inMatrix == VkVaProcMatrix::Unspecified) {
            inMatrix = outMatrix;
        }
        if (outMatrix == VkVaProcMatrix::Unspecified) {
            outMatrix = inMatrix;
        }
    }
    if (!rgbIn && (inMatrix == VkVaProcMatrix::Unspecified)) {
        inMatrix = VkVaProcMatrix::BT601;
    }
    if (!rgbOut && (outMatrix == VkVaProcMatrix::Unspecified)) {
        outMatrix = VkVaProcMatrix::BT601;
    }
    job->input.matrix = inMatrix;
    job->output.matrix = outMatrix;
    job->input.fullRange = rgbIn || (pipeline.input_color_properties.color_range == VA_SOURCE_RANGE_FULL);
    job->output.fullRange = rgbOut || (pipeline.output_color_properties.color_range == VA_SOURCE_RANGE_FULL);
    if (!rgbIn && !rgbOut && ((inMatrix != outMatrix) || (job->input.fullRange != job->output.fullRange))) {
        *why = "a Y'CbCr copy that changes the matrix or the range";
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    return VA_STATUS_SUCCESS;
}

void VkVaFillProcPipelineCaps(const VkVaProfileCaps& caps, VAProcPipelineCaps* pipelineCaps) {
    pipelineCaps->pipeline_flags = 0;
    pipelineCaps->filter_flags = 0;
    pipelineCaps->num_forward_references = 0;
    pipelineCaps->num_backward_references = 0;
    pipelineCaps->input_color_standards = g_colorStandards;
    pipelineCaps->num_input_color_standards = sizeof(g_colorStandards) / sizeof(g_colorStandards[0]);
    pipelineCaps->output_color_standards = g_colorStandards;
    pipelineCaps->num_output_color_standards = sizeof(g_colorStandards) / sizeof(g_colorStandards[0]);
    pipelineCaps->rotation_flags = 1u << VA_ROTATION_NONE;
    pipelineCaps->blend_flags = 0;
    pipelineCaps->mirror_flags = 0;
    pipelineCaps->num_additional_outputs = 0;
    pipelineCaps->max_input_width = caps.maxWidth;
    pipelineCaps->max_input_height = caps.maxHeight;
    pipelineCaps->min_input_width = caps.minWidth;
    pipelineCaps->min_input_height = caps.minHeight;
    pipelineCaps->max_output_width = caps.maxWidth;
    pipelineCaps->max_output_height = caps.maxHeight;
    pipelineCaps->min_output_width = caps.minWidth;
    pipelineCaps->min_output_height = caps.minHeight;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
