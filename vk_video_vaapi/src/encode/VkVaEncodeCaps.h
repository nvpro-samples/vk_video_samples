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
 * VkVaEncodeCaps.h: the VA encode configurations a device's Vulkan encode capabilities give.
 *
 * A device backend fills one VkVaEncodeProbe for each Vulkan encode profile and tuning mode it can
 * create a session for; VkVaEncodeProfileCaps turns the probes of one VA (profile, entry point) into
 * the capability entry the driver core reports: RT formats and surface layouts, picture sizes, and
 * the encode attributes of vaGetConfigAttributes. The capture driver runs a recorded device's probes
 * through the same function, so a capture sees what the device driver reports. No Vulkan call.
 *
 * VA profile to Vulkan profile:
 *   H.264 ConstrainedBaseline, Main, High   H.264 encode, profile_idc 66, 77, 100; 4:2:0 8-bit
 *   H.264 High10                            H.264 encode, profile_idc 110; 4:2:0 10-bit
 *   H.264 High422                           H.264 encode, profile_idc 122; 4:2:2 8-bit and 10-bit
 *   H.264 High444Predictive                 H.264 encode, profile_idc 244; 4:4:4 8-bit
 *   HEVC Main, Main10                       H.265 encode, Main and Main 10; 4:2:0 8-bit and 10-bit
 *   HEVC Main422_10                         H.265 encode, range extensions; 4:2:2 8-bit and 10-bit
 *   HEVC Main444                            H.265 encode, range extensions; 4:4:4 8-bit
 *   HEVC Main444_10                         H.265 encode, range extensions; 4:4:4 8-bit and 10-bit
 *   AV1 Profile 0                           AV1 encode, Main; 4:2:0 8-bit and 10-bit
 * Entry point to tuning mode: VAEntrypointEncSlice high quality, VAEntrypointEncSliceLP low latency.
 * The tuning mode is part of the Vulkan profile, so each entry point has its own probes; the quality
 * levels differ between them.
 *
 * The attributes are those this driver implements, each where every probe of the entry point has
 * the capability it needs.
 */

#ifndef VK_VA_ENCODE_CAPS_H_
#define VK_VA_ENCODE_CAPS_H_

#if VA_API_SUPPORT

#include <va/va.h>
#include <vulkan/vulkan.h>

#include <cstdint>
#include <utility>
#include <vector>

#include "VkVaBackend.h"

namespace vk {
namespace video {
namespace vaapi {

// The Vulkan encode profile of a VA encode configuration.
struct VkVaEncodeProfile {
    VkVideoCodecOperationFlagBitsKHR codecOperation = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    // StdVideoH264ProfileIdc, StdVideoH265ProfileIdc or StdVideoAV1Profile.
    uint32_t stdProfile = 0;
    VkVideoChromaSubsamplingFlagBitsKHR chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    // The luma and chroma bit depth.
    VkVideoComponentBitDepthFlagBitsKHR bitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    VkVideoEncodeTuningModeKHR tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR;

    bool operator==(const VkVaEncodeProfile& other) const {
        return (codecOperation == other.codecOperation) && (stdProfile == other.stdProfile) &&
               (chromaSubsampling == other.chromaSubsampling) && (bitDepth == other.bitDepth) && (tuningMode == other.tuningMode);
    }
};

// What a device states for one Vulkan encode profile. The structures are copies without their pNext
// chains; codec is the member of the profile's codec operation.
struct VkVaEncodeProbe {
    VkVaEncodeProfile profile;
    // The implementation (VkPhysicalDeviceDriverProperties::driverID), for the rules of one driver
    // (VkVaH265MaxSliceSegments); VK_DRIVER_ID_MAX_ENUM for a probe that names none.
    VkDriverId driverID = VK_DRIVER_ID_MAX_ENUM;
    // VkPhysicalDeviceProperties::driverVersion, in the implementation's own encoding: Mesa's is
    // VK_MAKE_VERSION(major, minor, patch).
    uint32_t driverVersion = 0;
    VkVideoCapabilitiesKHR capabilities = {.sType = VK_STRUCTURE_TYPE_VIDEO_CAPABILITIES_KHR};
    VkVideoEncodeCapabilitiesKHR encodeCapabilities = {.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_CAPABILITIES_KHR};
    union {
        VkVideoEncodeH264CapabilitiesKHR h264;
        VkVideoEncodeH265CapabilitiesKHR h265;
        VkVideoEncodeAV1CapabilitiesKHR av1;
    } codec = {};
    // The formats the video format query lists for VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR.
    std::vector<VkFormat> inputFormats;
    // VK_KHR_video_encode_quantization_map, where the device encodes with a quantization delta map
    // (VK_VIDEO_ENCODE_CAPABILITY_QUANTIZATION_DELTA_MAP_BIT_KHR): the map's format and texel size (the
    // linear signed format the encode context writes, R8_SINT, R16_SINT or R32_SINT, the first the format
    // query lists; UNDEFINED and
    // 0x0 for none), its largest extent in texels, and the range of its values (H.264 and H.265 QP
    // deltas, AV1 quantizer index deltas).
    VkFormat deltaMapFormat = VK_FORMAT_UNDEFINED;
    VkExtent2D deltaMapTexelSize = {};
    VkExtent2D maxDeltaMapExtent = {};
    int32_t minDelta = 0;
    int32_t maxDelta = 0;
    // VK_KHR_video_encode_intra_refresh: the modes, the longest cycle and the active references a picture
    // of a cycle may use; 0 without the extension.
    VkVideoEncodeIntraRefreshModeFlagsKHR intraRefreshModes = 0;
    uint32_t maxIntraRefreshCycleDuration = 0;
    uint32_t maxIntraRefreshActiveReferences = 0;
};

// The VA (profile, entry point) pairs this driver encodes, in the order a capability table lists them.
const std::vector<std::pair<VAProfile, VAEntrypoint>>& VkVaEncodeConfigurations();

// The Vulkan profile of a VA encode configuration of one RT format (one VA_RT_FORMAT_* bit); false
// when the driver has no Vulkan encode for it.
bool VkVaEncodeProfileOf(VAProfile profile, VAEntrypoint entrypoint, uint32_t rtFormat, VkVaEncodeProfile* encodeProfile);

// The Vulkan profiles of every configuration and RT format whose codec is among codecs, each once: what a
// device is probed for.
std::vector<VkVaEncodeProfile> VkVaEncodeProfiles(VkVideoCodecOperationFlagsKHR codecs);

// The capability entry of one VA (profile, entry point) from a device's probes: the probes of the
// Vulkan profiles VkVaEncodeProfileOf names for it, at each RT format, take part; probes of other
// profiles are ignored. Picture sizes and limits are those every RT format meets. False when no RT
// format of the pair has a probe that takes its surface format as input.
bool VkVaEncodeProfileCaps(VAProfile profile, VAEntrypoint entrypoint, const std::vector<VkVaEncodeProbe>& probes,
                           VkVaProfileCaps* caps);

// Whether the device encodes the profile its probe answers for. Mesa ANV before 25.3.0 answers for H.264 encode of any
// bit depth, which it checks for decode only; its H.264 encoder codes 8-bit samples.
bool VkVaEncodeProbeHolds(const VkVaEncodeProbe& probe);

// Whether the driver encodes H.264 of a chroma subsampling with CABAC (VkVaEncodeConfig::h264Cabac): the device's
// Std syntax flags say entropy_coding_mode_flag may be set. NVIDIA's driver says so for every profile and codes
// 4:4:4 with CAVLC only: it creates no session parameters from a 4:4:4 PPS with the flag.
bool VkVaH264CodesCabac(VkDriverId driver, const VkVideoEncodeH264CapabilitiesKHR& caps,
                        VkVideoChromaSubsamplingFlagBitsKHR chroma);

// The least max_transform_hierarchy_depth_inter and _intra the H.265 SPS handed to the implementation needs
// (VkVaEncodeConfig::h265MinTransformDepth), 0 for no bound. RADV codes transform trees deeper than the SPS's
// depths and writes the application's depths into the SPS: it replaces the coding and transform block sizes
// with its capabilities' (the largest CTB, the smallest transform block) and reports hasStdSPSOverrides, but
// keeps these two fields, so a decoder reads every coding unit's transform tree wrong. On RADV the bound is
// the deepest tree those block sizes allow, CtbLog2 - MinTbLog2. Other drivers code the SPS's depths.
uint32_t VkVaH265MinTransformDepth(VkDriverId driver, const VkVideoEncodeH265CapabilitiesKHR& caps);

// The most H.265 slice segments of a picture the driver encodes with (VAConfigAttribEncMaxSlices,
// VkVaEncodeConfig::h265MaxSliceSegments): the device's maxSliceSegmentCount, and one on Mesa ANV
// (VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA), which hangs the GPU on a picture of several slice segments
// (Mesa 26.2.4, Raptor Lake-S).
uint32_t VkVaH265MaxSliceSegments(VkDriverId driver, const VkVideoEncodeH265CapabilitiesKHR& caps);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_ENCODE_CAPS_H_
