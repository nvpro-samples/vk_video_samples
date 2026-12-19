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

#ifndef _VULKANVIDEODRIVERQUIRKS_H_
#define _VULKANVIDEODRIVERQUIRKS_H_

#include "VkCodecUtils/VulkanDeviceContext.h"

// Behaviour of specific Vulkan Video drivers that a valid application has to accommodate, keyed by the
// driver's VkDriverId and version. Every entry names the driver versions it applies to and what the
// application does about it; a driver without an entry gets the plain Vulkan behaviour.
struct VulkanVideoDriverQuirks {
    // The driver writes per-session VP9 state (probability tables, segment IDs) on the host while it
    // records vkCmdDecodeVideoKHR, into memory the decodes already submitted still read and write. A VP9
    // decode is recorded only after the previous decode of the session has completed.
    // Mesa ANV (VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA) before 26.3.0: anv_update_vp9_tables() and
    // anv_vp9_reset_segment_id() in src/intel/vulkan/anv_video.c.
    bool vp9DecodeRecordAfterPreviousDecode = false;

    // The driver sizes the H.265 decode session's row and column stores (deblocking, SAO, metadata) from
    // the session's maxCodedExtent with formulas that do not cover every stream of that size: a session
    // created at the picture size hangs the GPU on some streams (2560x1600 without tiles, 832x480 with
    // tiles, all with 64x64 CTBs) that decode at a larger session extent. H.265 sessions are created at the
    // largest coded extent the profile allows. Mesa ANV, every version so far: get_h265_video_mem_size() in
    // src/intel/vulkan/anv_video.c.
    bool h265DecodeSessionAtMaxCodedExtent = false;

    // The driver's encode DPB images cannot be read: the video format query lists TRANSFER_SRC for
    // VIDEO_ENCODE_DPB, but the image is a raw allocation of the encoder's reconstruction buffers with no
    // plane layout, so a copy from it reads nothing. The encoder does not read its reconstructed pictures
    // back (no --psnr reconstruction) and creates the DPB without TRANSFER_SRC. Mesa RADV
    // (VK_DRIVER_ID_MESA_RADV), every version so far: radv_video_get_enc_dpb_image() in
    // src/amd/vulkan/radv_video_enc.c, which radv_image.c calls instead of laying out the planes.
    bool encodeDpbNotReadable = false;

    static VulkanVideoDriverQuirks Query(const VulkanDeviceContext* vkDevCtx) {
        VulkanVideoDriverQuirks quirks;
        if ((vkDevCtx == nullptr) || (vkDevCtx->getPhysicalDevice() == VK_NULL_HANDLE)) {
            return quirks;
        }
        VkPhysicalDeviceDriverProperties driverProperties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 properties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driverProperties};
        vkDevCtx->GetPhysicalDeviceProperties2(vkDevCtx->getPhysicalDevice(), &properties);
        if (driverProperties.driverID == VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA) {
            // Mesa reports its own release as driverVersion (VK_MAKE_VERSION(major, minor, patch)).
            const uint32_t version = properties.properties.driverVersion;
            quirks.vp9DecodeRecordAfterPreviousDecode = (version < VK_MAKE_VERSION(26, 3, 0));
            quirks.h265DecodeSessionAtMaxCodedExtent = true;
        }
        if (driverProperties.driverID == VK_DRIVER_ID_MESA_RADV) {
            quirks.encodeDpbNotReadable = true;
        }
        return quirks;
    }
};

#endif /* _VULKANVIDEODRIVERQUIRKS_H_ */
