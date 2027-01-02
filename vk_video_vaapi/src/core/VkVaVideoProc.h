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
 * VkVaVideoProc.h: video processing (VAEntrypointVideoProc), device-free.
 *
 * A VA processing picture is one VAProcPipelineParameterBuffer: the input surface, a rectangle of it, the
 * rectangle of the target it fills and the color standard of each side. The driver scales, crops and
 * converts between the Y'CbCr surface layouts (4:2:0, 4:2:2 and 4:4:4 at 8, 10 and 12 bits), and between
 * them and RGBA/RGBX/BGRA/BGRX; it has no filters (vaQueryVideoProcFilters lists none), no rotation,
 * mirroring, blending, references or additional outputs. The core takes a snapshot of the pipeline buffer
 * at vaRenderPicture (VkVaProcPipelineSnapshot), the backend translates the picture into a job
 * (VkVaTranslateProcPicture) and runs it.
 *
 * Every layout that a decode or an encode configuration gives a surface is a processing layout too, where the
 * device makes the filter's images of it. A player converts a picture it cannot show through this entry
 * point, and may learn of a refused layout only when the first picture arrives.
 */

#ifndef VK_VA_VIDEO_PROC_H_
#define VK_VA_VIDEO_PROC_H_

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_vpp.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "VkVaBackend.h"
#include "VkVaObjects.h"

namespace vk {
namespace video {
namespace vaapi {

// The Y'CbCr matrix of one side of a job; an RGB side has none (Unspecified).
enum class VkVaProcMatrix : uint32_t { Unspecified, BT601, BT709, BT2020 };

// What a job reads or writes of a surface: its layout and size.
struct VkVaProcSurfaceInfo {
    uint32_t fourcc = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

// One side of a job: the surface's layout, the rectangle, and for Y'CbCr its matrix and range.
struct VkVaProcSide {
    VASurfaceID surface = VA_INVALID_SURFACE;
    uint32_t fourcc = 0;
    VARectangle region = {};
    VkVaProcMatrix matrix = VkVaProcMatrix::Unspecified;  // Y'CbCr only
    bool fullRange = false;                               // Y'CbCr only; RGB is always full range
};

// A processing picture: the input's rectangle scaled into the output's rectangle, which starts at (0, 0).
struct VkVaProcJob {
    VkVaProcSide input;
    VkVaProcSide output;
};

// The capability entry of the processing configuration (VAProfileNone, VAEntrypointVideoProc): every surface
// layout of the Y'CbCr RT formats in yuvRtFormats (VA_RT_FORMAT_* bits), RGBA and RGBX, and BGRA and BGRX with
// bgra; pictures from 16x16 up to maxWidth x maxHeight.
VkVaProfileCaps VkVaVideoProcProfileCaps(uint32_t yuvRtFormats, bool bgra, uint32_t maxWidth, uint32_t maxHeight);

// The image format of an RGB layout the pipeline writes (VA_FOURCC_RGBA, _RGBX, _BGRA or _BGRX), for
// vaQueryImageFormats: 32 bits per pixel, the bytes in the order the fourcc names them.
VAImageFormat VkVaProcImageFormat(uint32_t fourcc);

// A VAProcPipelineParameterBuffer points at its two rectangles in the client's memory, which the client may
// change after vaRenderPicture. The picture takes a snapshot of such a buffer instead: the structure with the
// rectangles it names appended, its pointers naming the copies, as one element of the whole size. The other
// pointers (filters, references, blend state, additional outputs) are kept as the client wrote them: the
// translator refuses a picture that names any of them and never reads through them. *snapshot stays null
// for a buffer of another type, or one smaller than the structure.
VAStatus VkVaProcPipelineSnapshot(const VkVaBuffer& buffer, std::shared_ptr<VkVaBuffer>* snapshot);

// The job of a processing picture of the configuration caps describes. surfaceInfo gives the layout and size of a
// surface id, false for an id that names no surface. Refuses (with *why saying what) a picture with no pipeline
// buffer or several, any other buffer, filters (VA_STATUS_ERROR_UNSUPPORTED_FILTER), references, rotation,
// mirroring, blending, additional outputs, a field (VA_STATUS_ERROR_UNIMPLEMENTED), a surface layout caps does not
// list (VA_STATUS_ERROR_INVALID_IMAGE_FORMAT), a rectangle outside its surface, an output rectangle that does not
// start at (0, 0), a Y'CbCr source rectangle that does not start on a chroma sample
// (VA_STATUS_ERROR_INVALID_PARAMETER), RGB to RGB, a Y'CbCr-to-Y'CbCr change of matrix or range, and a color
// standard the pipeline does not take (VA_STATUS_ERROR_UNIMPLEMENTED).
VAStatus VkVaTranslateProcPicture(const VkVaPicture& picture, const VkVaProfileCaps& caps,
                                  const std::function<bool(VASurfaceID, VkVaProcSurfaceInfo*)>& surfaceInfo, VkVaProcJob* job,
                                  std::string* why);

// vaQueryVideoProcPipelineCaps for the processing configuration of caps. The color standard lists are the
// driver's own arrays; the pixel-format members are left as the client gave them (vaQuerySurfaceAttributes
// lists the formats).
void VkVaFillProcPipelineCaps(const VkVaProfileCaps& caps, VAProcPipelineCaps* pipelineCaps);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_VIDEO_PROC_H_
