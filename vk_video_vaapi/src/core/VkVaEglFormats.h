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
 * VkVaEglFormats.h: the DRM format that names the chroma plane of an exported surface.
 *
 * A surface exported with a layer for each plane names the chroma plane with a DRM format. drm_fourcc.h calls a
 * texel with Cb in its low bits and Cr in its high ones GR88 or GR1616. An importer that looks the name up there,
 * such as libplacebo, needs that one. A client that draws with OpenGL, such as mpv, Kodi or Firefox, passes the name on
 * to EGL, and EGL implementations differ: Mesa's lists the texel as GR88 and GR1616, NVIDIA's as RG88 and RG1616. A
 * name that EGL does not list leaves the client with software decoding.
 *
 * The export does not say who will import it. What the process shows decides:
 *   - mpv and Kodi export on the thread that draws, where their EGL display is current: the formats of that display.
 *   - Firefox exports on a decoder thread without a display and passes the name to EGL later. So on a device whose own
 *     EGL lists RG88 and RG1616, an export without a display has one of those names.
 *   - FFmpeg's libplacebo filter has no display either: with the shared library of libplacebo in the process, an export
 *     without a display has the name of drm_fourcc.h. A program that links libplacebo statically does not show it.
 *   - On every other device an export without a display has the name of drm_fourcc.h.
 */

#ifndef VK_VA_EGL_FORMATS_H_
#define VK_VA_EGL_FORMATS_H_

#if VA_API_SUPPORT

#include <cstdint>
#include <vector>

namespace vk {
namespace video {
namespace vaapi {

// The DRM formats that the EGL display current on the calling thread imports from dma-bufs. Empty when the process
// has no libEGL.so.1 loaded, when the thread has no current display and when the display does not list its formats
// (EGL_EXT_image_dma_buf_import_modifiers). Loads no library and opens no file. The calls are EGL calls of the
// thread: eglGetError reports on them next.
std::vector<uint32_t> VkVaCurrentEglFormats();

// The name of an exported plane: drmName, which drm_fourcc.h has for it, or eglName. With a display current on the
// calling thread that lists its formats, eglName when it lists that one and not drmName. Without such a display, eglName
// when the EGL of the device's driver lists eglName only (eglNamesRg), unless a shared library of libplacebo is loaded.
uint32_t VkVaExportedPlaneName(uint32_t drmName, uint32_t eglName, bool eglNamesRg);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_EGL_FORMATS_H_
