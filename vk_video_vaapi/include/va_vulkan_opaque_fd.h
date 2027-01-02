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

// Experimental Linux-only interop. Both endpoints use this header. No libva or DRM ABI is implied.
#ifndef VKVA_VA_VULKAN_OPAQUE_FD_H
#define VKVA_VA_VULKAN_OPAQUE_FD_H

#include <stdint.h>

// Private vaExportSurfaceHandle type. Only VA_EXPORT_SURFACE_READ_ONLY is valid.
#define VKVA_MEM_TYPE_OPAQUE_FD_V1 0x7676f001u

typedef struct VkvaOpaqueFrame {
    uint32_t size;  // caller initializes to sizeof(VkvaOpaqueFrame)
    int32_t memory_fd;
    int32_t timeline_fd;
    uint32_t memory_type_index;
    uint64_t allocation_size;
    uint8_t device_uuid[16];
    uint8_t driver_uuid[16];
    uint32_t format;                         // VkFormat
    uint32_t flags;                          // VkImageCreateFlags
    uint32_t usage;                          // VkImageUsageFlags
    uint32_t width, height;                  // allocation extent
    uint32_t visible_width, visible_height;  // VA surface extent
    uint32_t dedicated;                      // nonzero for VkMemoryDedicatedAllocateInfo
    uint32_t family_count;                   // 0 for exclusive, otherwise 2 or 3 for concurrent
    uint32_t families[3];
} VkvaOpaqueFrame;

// The producer releases the image in GENERAL layout to VK_QUEUE_FAMILY_EXTERNAL and
// signals timeline value 1. The client must wait for 1, acquire from EXTERNAL, finish
// all reads, release back to EXTERNAL in GENERAL and signal 2. Use the same physical
// device, driver and image parameters. No VA access (including decoder reference use)
// during this handoff. Return the image by calling vaSyncSurface after signaling 2.
// The caller owns both fds and must close them or transfer them to Vulkan exactly once.
// Abort the decode if an import fails. Never recycle an image without a confirmed return.
#endif
