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
 * VkVaCapabilityModel.h: the VA configurations of a Vulkan device, from what its queries report.
 *
 * The device (VkVaDevice) runs the Vulkan queries for every VA decode profile the driver can offer
 * and records their answers in a VkVaDeviceProbe. VkVaTranslateCapabilities turns a probe into the
 * VA configurations, surface formats, image formats and limits, with no Vulkan call, so the
 * translation is tested on recorded probes of each GPU (VkVaProbeToText, VkVaProbeFromText).
 *
 * A VA profile is offered when the device decodes one of its candidates, the required one where it has
 * one, and a translator exists for it. A candidate is one Vulkan profile with one chroma subsampling and bit
 * depth: H.265 Main10, AV1 Profile 0, VP9 Profile 2 and every 4:2:2 and 4:4:4 profile have several. Its RT format
 * comes with it, and the RT format gives the layouts of the surfaces (VkVaPixelLayout.h).
 */

#ifndef VK_VA_CAPABILITY_MODEL_H_
#define VK_VA_CAPABILITY_MODEL_H_

#if VA_API_SUPPORT

#include <va/va.h>
#include <vulkan/vulkan.h>

#include <optional>
#include <string>
#include <vector>

#include "VkVaBackend.h"
#include "VkVaVideoFormat.h"

namespace vk {
namespace video {
namespace vaapi {

// One VA decode profile at one chroma subsampling and bit depth, and the Vulkan video profile that decodes it.
struct VkVaDecodeCandidate {
    VAProfile profile = VAProfileNone;
    VkVideoCodecOperationFlagBitsKHR codec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    uint32_t stdProfile = 0;  // StdVideoH264ProfileIdc, StdVideoH265ProfileIdc, StdVideoAV1Profile, StdVideoVP9Profile
    VkVideoChromaSubsamplingFlagBitsKHR chroma = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
    VkVideoComponentBitDepthFlagsKHR bitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
    uint32_t rtFormat = 0;                  // VA_RT_FORMAT_*
    VkFormat format = VK_FORMAT_UNDEFINED;  // the surfaces' Vulkan format
    // The profile is offered only on a device that decodes this format: it is what the profile adds to a
    // smaller one, whose streams the other candidates of the profile are.
    bool required = false;
};

// The candidates, in the order vaQueryConfigProfiles lists their profiles.
const std::vector<VkVaDecodeCandidate>& VkVaDecodeCandidates();

// What the device reports for one candidate.
struct VkVaDecodeProbe {
    VkVaDecodeCandidate candidate;
    VkResult result = VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;  // vkGetPhysicalDeviceVideoCapabilitiesKHR
    VkExtent2D minCodedExtent = {};
    VkExtent2D maxCodedExtent = {};
    VkExtent2D pictureAccessGranularity = {};
    VkDeviceSize minBitstreamBufferOffsetAlignment = 0;
    VkDeviceSize minBitstreamBufferSizeAlignment = 0;
    uint32_t maxDpbSlots = 0;
    uint32_t maxActiveReferencePictures = 0;
    VkVideoCapabilityFlagsKHR flags = 0;
    VkVideoDecodeCapabilityFlagsKHR decodeFlags = 0;
    // The candidate's format is among the formats the video format query lists for decode output
    // and DPB usage.
    bool formatListed = false;
    // H.264: the device decodes the profile with the interlaced (interleaved lines) layout too.
    bool interlaced = false;
};

struct VkVaDeviceProbe {
    std::string deviceName;  // VkPhysicalDeviceProperties::deviceName
    std::string driverName;  // VkPhysicalDeviceDriverProperties
    std::string driverInfo;
    uint32_t vendorId = 0;
    uint32_t deviceId = 0;
    // Surfaces are exported as dma-bufs with this DRM format modifier; 0 when the device exports none.
    uint64_t surfaceModifier = 0;
    // Surfaces can be encode inputs too (VIDEO_ENCODE_SRC with the decode usages).
    bool surfacesEncodeInput = false;
    std::vector<VkVaDecodeProbe> decode;
};

// One VA-owned allocation choice per Vulkan format. An absent modifier denotes a
// private, optimally tiled image. DRM_FORMAT_MOD_LINEAR is a real modifier with value zero.
struct VkVaSurfaceCaps {
    std::optional<uint64_t> modifier;
    bool usable = false;
    bool encodeInput = false;
    bool importable = false;  // at least one supported PRIME_2 layout

    bool Shared() const { return modifier.has_value() || importable; }
    bool AcceptsTiling(VkImageTiling tiling) const { return usable && (modifier || tiling == VK_IMAGE_TILING_OPTIMAL); }
    uint32_t MemoryTypes(VAEntrypoint entrypoint, bool linearImport) const;
    VAStatus CheckRequest(const VkVaSurfaceRequest& request, bool linearImport) const;
};

// Some older implementations accept a profile but read the input at the wrong depth.
bool VkVaSupportsEncode(const VkVaDeviceProbe& probe, VAProfile profile);

// The VA capabilities of a probe. hasTranslator says which VA profiles the driver can translate.
VkVaCapabilities VkVaTranslateCapabilities(const VkVaDeviceProbe& probe, bool (*hasTranslator)(VAProfile));

// Adds an encode configuration (VkVaEncodeProfileCaps) to a device's capabilities, with the image formats and the
// size of its surfaces: a device may encode formats it does not decode.
void VkVaAddEncodeCaps(VkVaProfileCaps encode, VkVaCapabilities* caps);

// The probe of a candidate, or nullptr when the probe has none.
const VkVaDecodeProbe* VkVaFindProbe(const VkVaDeviceProbe& probe, VAProfile profile, VkVideoChromaSubsamplingFlagsKHR chroma,
                                     VkVideoComponentBitDepthFlagsKHR bitDepth);

// The text form of a probe: one line per fact. From text, false and *error for text that is not one.
std::string VkVaProbeToText(const VkVaDeviceProbe& probe);
bool VkVaProbeFromText(const std::string& text, VkVaDeviceProbe* probe, std::string* error);

// The text form of capabilities, one line per configuration, for comparisons with a golden file.
std::string VkVaCapabilitiesToText(const VkVaCapabilities& caps);

// The name of a VA profile (va.h's enumerator without VAProfile), or its number.
std::string VkVaProfileName(VAProfile profile);

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT

#endif  // VK_VA_CAPABILITY_MODEL_H_
