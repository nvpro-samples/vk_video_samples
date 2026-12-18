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
 * va_vulkan.h: what vulkan_drv_video.so adds to VA-API, for clients that know it. A client that does not
 * use it gets the driver's default behaviour; another VA driver answers VA_ATTRIB_NOT_SUPPORTED to the
 * query and refuses the attribute in vaCreateConfig, so a client queries first.
 *
 * How a decode into a shared surface completes. A surface is shared when its memory is a dma-buf another
 * process or API may read with no VA call in between: a surface imported from a dma-buf (DRM_PRIME,
 * DRM_PRIME_2), or one the client exported (vaExportSurfaceHandle). A decode into any other surface
 * returns from vaEndPicture after its submit: the client reads it through the driver (vaSyncSurface,
 * vaGetImage, an encode), which waits for it.
 *
 * vaGetConfigAttributes of a decode entry point (VAEntrypointVLD) reports the modes the driver supports,
 * as a bit field, in the attribute VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC. vaCreateConfig takes one of
 * them for the decode contexts of the configuration; without the attribute a configuration has
 * VKVA_SHARED_SURFACE_SYNC_END_PICTURE.
 *
 *   END_PICTURE   vaEndPicture returns after the decode completes. A client that reads the dma-buf after
 *                 vaEndPicture with no other synchronization (Chromium) needs it: NVIDIA's GL and Vulkan
 *                 drivers do not wait for a dma-buf's implicit fences. The CPU of the decoding thread
 *                 waits for every picture.
 *   CLIENT        vaEndPicture returns after the submit. The client calls vaSyncSurface (or vaGetImage)
 *                 before anything reads the surface, as FFmpeg and GStreamer do; a thread of its own can
 *                 wait while the decoding thread submits the next picture.
 *   DMABUF_FENCE  vaEndPicture returns after the submit, having added the decode's completion to the
 *                 surface's dma-buf as a write fence (DMA_BUF_IOCTL_IMPORT_SYNC_FILE). A reader that waits
 *                 for the dma-buf's fences, through implicit synchronization or by exporting them
 *                 (DMA_BUF_IOCTL_EXPORT_SYNC_FILE) and waiting on the GPU, reads the finished picture; no
 *                 CPU waits. Reported where the device exports sync files from semaphores
 *                 (VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT) and the kernel imports them into
 *                 dma-bufs (Linux 6.0).
 *
 * Which threads may wait for an encode. vaGetConfigAttributes of an encode entry point (VAEntrypointEncSlice,
 * VAEntrypointEncSliceLP) reports, as a bit field, the attribute VKVA_CONFIG_ATTRIB_ENCODE_SYNC. It describes
 * the driver and chooses nothing: vaCreateConfig takes any set of the reported bits and the configuration
 * behaves the same, and vaQueryConfigAttributes reports the attribute only for a configuration made with it.
 *
 *   ANY_THREAD    vaSyncSurface on an encode's input surface, and vaSyncBuffer, vaMapBuffer and
 *                 vaUnmapBuffer on its coded buffer, may be called on any thread, alongside every other call
 *                 of the display, those on the encode's own context included. The wait holds no lock that
 *                 vaBeginPicture, vaRenderPicture or vaEndPicture of any context takes, so one thread can
 *                 wait for an encode while another submits the next. A client that serializes its VA calls
 *                 under a lock of its own (Chromium) may make these calls outside it.
 */

#ifndef VA_VULKAN_H_
#define VA_VULKAN_H_

/* A VAConfigAttribType value outside libva's enumeration: "vv" and 1. */
#define VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC 0x76760001u

#define VKVA_SHARED_SURFACE_SYNC_END_PICTURE 0x00000001u
#define VKVA_SHARED_SURFACE_SYNC_CLIENT 0x00000002u
#define VKVA_SHARED_SURFACE_SYNC_DMABUF_FENCE 0x00000004u

/* A VAConfigAttribType value outside libva's enumeration: "vv" and 2. */
#define VKVA_CONFIG_ATTRIB_ENCODE_SYNC 0x76760002u

#define VKVA_ENCODE_SYNC_ANY_THREAD 0x00000001u

#endif /* VA_VULKAN_H_ */
