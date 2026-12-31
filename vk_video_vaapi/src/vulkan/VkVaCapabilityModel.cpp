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

#include "VkVaCapabilityModel.h"

#include <vk_video/vulkan_video_codec_av1std.h>
#include <vk_video/vulkan_video_codec_h264std.h>
#include <vk_video/vulkan_video_codec_h265std.h>
#include <vk_video/vulkan_video_codec_vp9std.h>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <sstream>

#include "VkVaDriver.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

constexpr VkFormat kNv12 = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
constexpr VkFormat kP010 = VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16;
constexpr VkFormat kP012 = VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16;

uint32_t BitsOf(VkVideoComponentBitDepthFlagsKHR depth) {
    switch (depth) {
        case VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR:
            return 8;
        case VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR:
            return 10;
        case VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR:
            return 12;
        default:
            return 0;
    }
}

VkVideoComponentBitDepthFlagsKHR DepthOf(uint32_t bits) {
    switch (bits) {
        case 8:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
        case 10:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
        case 12:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR;
        default:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_INVALID_KHR;
    }
}

std::string FourccName(uint32_t fourcc) {
    std::string name(4, ' ');
    for (int i = 0; i < 4; i++) {
        name[i] = static_cast<char>((fourcc >> (8 * i)) & 0xff);
    }
    return name;
}

VAImageFormat ImageFormatOf(uint32_t fourcc) {
    VAImageFormat format = {};
    format.fourcc = fourcc;
    format.byte_order = VA_LSB_FIRST;
    format.bits_per_pixel = ((fourcc == VA_FOURCC_NV12) || (fourcc == VA_FOURCC_I420) || (fourcc == VA_FOURCC_YV12)) ? 12 : 24;
    return format;
}

bool ParseExtent(const std::string& text, VkExtent2D* extent) {
    unsigned width = 0;
    unsigned height = 0;
    if (sscanf(text.c_str(), "%ux%u", &width, &height) != 2) {
        return false;
    }
    *extent = {width, height};
    return true;
}

}  // namespace

const std::vector<VkVaDecodeCandidate>& VkVaDecodeCandidates() {
    static const std::vector<VkVaDecodeCandidate> candidates = {
        {VAProfileH264ConstrainedBaseline, VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_BASELINE,
         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VA_RT_FORMAT_YUV420, VA_FOURCC_NV12,
         kNv12},
        {VAProfileH264Main, VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_MAIN,
         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VA_RT_FORMAT_YUV420, VA_FOURCC_NV12,
         kNv12},
        {VAProfileH264High, VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_HIGH,
         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VA_RT_FORMAT_YUV420, VA_FOURCC_NV12,
         kNv12},
        {VAProfileHEVCMain, VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_MAIN,
         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VA_RT_FORMAT_YUV420, VA_FOURCC_NV12,
         kNv12},
        // A Main 10 stream may carry 8-bit pictures, and Chromium requires VA_RT_FORMAT_YUV420 among
        // the RT formats of the profile: such pictures decode into NV12 surfaces.
        {VAProfileHEVCMain10, VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_MAIN_10,
         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR, VA_RT_FORMAT_YUV420_10, VA_FOURCC_P010,
         kP010},
        {VAProfileHEVCMain10, VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_MAIN,
         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VA_RT_FORMAT_YUV420, VA_FOURCC_NV12,
         kNv12},
        {VAProfileHEVCMain12, VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS,
         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR, VA_RT_FORMAT_YUV420_12, VA_FOURCC_P012,
         kP012},
        {VAProfileVP9Profile0, VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, STD_VIDEO_VP9_PROFILE_0,
         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VA_RT_FORMAT_YUV420, VA_FOURCC_NV12,
         kNv12},
        {VAProfileVP9Profile2, VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, STD_VIDEO_VP9_PROFILE_2,
         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR, VA_RT_FORMAT_YUV420_10, VA_FOURCC_P010,
         kP010},
        {VAProfileVP9Profile2, VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, STD_VIDEO_VP9_PROFILE_2,
         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR, VA_RT_FORMAT_YUV420_12, VA_FOURCC_P012,
         kP012},
        {VAProfileAV1Profile0, VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, STD_VIDEO_AV1_PROFILE_MAIN,
         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VA_RT_FORMAT_YUV420, VA_FOURCC_NV12,
         kNv12},
        {VAProfileAV1Profile0, VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, STD_VIDEO_AV1_PROFILE_MAIN,
         VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR, VA_RT_FORMAT_YUV420_10, VA_FOURCC_P010,
         kP010},
    };
    return candidates;
}

std::string VkVaProfileName(VAProfile profile) {
    switch (profile) {
        case VAProfileH264ConstrainedBaseline:
            return "H264ConstrainedBaseline";
        case VAProfileH264Main:
            return "H264Main";
        case VAProfileH264High:
            return "H264High";
        case VAProfileHEVCMain:
            return "HEVCMain";
        case VAProfileHEVCMain10:
            return "HEVCMain10";
        case VAProfileHEVCMain12:
            return "HEVCMain12";
        case VAProfileVP9Profile0:
            return "VP9Profile0";
        case VAProfileVP9Profile2:
            return "VP9Profile2";
        case VAProfileAV1Profile0:
            return "AV1Profile0";
        default:
            return std::to_string(static_cast<int>(profile));
    }
}

const VkVaDecodeProbe* VkVaFindProbe(const VkVaDeviceProbe& probe, VAProfile profile, VkVideoComponentBitDepthFlagsKHR bitDepth) {
    for (const VkVaDecodeProbe& decode : probe.decode) {
        if ((decode.candidate.profile == profile) && (decode.candidate.bitDepth == bitDepth)) {
            return &decode;
        }
    }
    return nullptr;
}

uint32_t VkVaSurfaceCaps::MemoryTypes(VAEntrypoint entrypoint, bool linearImport) const {
    uint32_t types = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
    // Legacy PRIME is a read-only linear source. A decoder must write its target.
    if (linearImport && entrypoint != VAEntrypointVLD) {
        types |= VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
    }
    if (importable) {
        types |= VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    }
    return types;
}

VAStatus VkVaSurfaceCaps::CheckRequest(const VkVaSurfaceRequest& request, bool linearImport) const {
    if (request.memoryType != VA_SURFACE_ATTRIB_MEM_TYPE_VA) {
        if (request.modifiers) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        if ((request.memoryType == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME && linearImport) ||
            (request.memoryType == VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 && importable)) {
            return VA_STATUS_SUCCESS;
        }
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    if (request.externalDescriptor ||
        (!modifier && (request.modifiers || (request.usageHint & VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT)))) {
        return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    // The driver's chosen export layout must belong to this surface's list.
    if (request.modifiers) {
        const auto& list = request.modifiers[request.externalIndex];
        if (!list.num_modifiers || !list.modifiers) {
            return VA_STATUS_ERROR_INVALID_PARAMETER;
        }
        const auto end = list.modifiers + list.num_modifiers;
        if (std::find(list.modifiers, end, *modifier) == end) {
            return VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
        }
    }
    return VA_STATUS_SUCCESS;
}

bool VkVaSupportsPrivateEncode(const VkVaDeviceProbe& probe, VAProfile profile) {
    // GB10 on these two driver builds encodes corrupt HEVC Main 10 pictures from P010.
    // Keep Main 10 decode and the independently verified AV1 P010 encoder available.
    return !(profile == VAProfileHEVCMain10 && probe.vendorId == 0x10de && probe.deviceId == 0x2e12 &&
             (probe.driverInfo == "580.196.07" || probe.driverInfo == "580.196.11"));
}

VkVaCapabilities VkVaTranslateCapabilities(const VkVaDeviceProbe& probe, bool (*hasTranslator)(VAProfile)) {
    VkVaCapabilities caps;
    caps.vendor = "Vulkan Video VA-API driver " VKVA_VERSION_STRING " for " + probe.deviceName + " (" + probe.driverName +
                  (probe.driverInfo.empty() ? "" : " " + probe.driverInfo) + ")";
    bool nv12 = false;
    bool p010 = false;
    bool p012 = false;
    for (const VkVaDecodeCandidate& candidate : VkVaDecodeCandidates()) {
        const VkVaDecodeProbe* decode = VkVaFindProbe(probe, candidate.profile, candidate.bitDepth);
        if ((decode == nullptr) || (decode->result != VK_SUCCESS) || !decode->formatListed ||
            ((hasTranslator != nullptr) && !hasTranslator(candidate.profile))) {
            continue;
        }
        VkVaProfileCaps* entry = nullptr;
        for (VkVaProfileCaps& existing : caps.configs) {
            if (existing.profile == candidate.profile) {
                entry = &existing;
            }
        }
        if (entry == nullptr) {
            caps.configs.emplace_back();
            entry = &caps.configs.back();
            entry->profile = candidate.profile;
            entry->entrypoint = VAEntrypointVLD;
            entry->minWidth = decode->minCodedExtent.width;
            entry->minHeight = decode->minCodedExtent.height;
            entry->maxWidth = decode->maxCodedExtent.width;
            entry->maxHeight = decode->maxCodedExtent.height;
        }
        // The sizes every bit depth of the profile decodes.
        entry->minWidth = std::max(entry->minWidth, decode->minCodedExtent.width);
        entry->minHeight = std::max(entry->minHeight, decode->minCodedExtent.height);
        entry->maxWidth = std::min(entry->maxWidth, decode->maxCodedExtent.width);
        entry->maxHeight = std::min(entry->maxHeight, decode->maxCodedExtent.height);
        entry->rtFormats |= candidate.rtFormat;
        entry->fourccs.emplace_back(candidate.rtFormat, candidate.fourcc);
        caps.maxSurfaceWidth = std::max(caps.maxSurfaceWidth, decode->maxCodedExtent.width);
        caps.maxSurfaceHeight = std::max(caps.maxSurfaceHeight, decode->maxCodedExtent.height);
        nv12 = nv12 || (candidate.fourcc == VA_FOURCC_NV12);
        p010 = p010 || (candidate.fourcc == VA_FOURCC_P010);
        p012 = p012 || (candidate.fourcc == VA_FOURCC_P012);
    }
    // An NV12 surface also reads and writes as planar I420 and YV12, which Chromium's decode_test hashes.
    if (nv12) {
        caps.imageFormats.push_back(ImageFormatOf(VA_FOURCC_NV12));
        caps.imageFormats.push_back(ImageFormatOf(VA_FOURCC_I420));
        caps.imageFormats.push_back(ImageFormatOf(VA_FOURCC_YV12));
    }
    if (p010) {
        caps.imageFormats.push_back(ImageFormatOf(VA_FOURCC_P010));
    }
    if (p012) {
        caps.imageFormats.push_back(ImageFormatOf(VA_FOURCC_P012));
    }
    return caps;
}

std::string VkVaProbeToText(const VkVaDeviceProbe& probe) {
    std::ostringstream text;
    char line[512];
    snprintf(line, sizeof(line), "device 0x%04x 0x%04x %s\n", probe.vendorId, probe.deviceId, probe.deviceName.c_str());
    text << line;
    text << "driver-name " << probe.driverName << "\n";
    // A probe recorded without the driver's version has no driver-info line.
    if (!probe.driverInfo.empty()) {
        text << "driver-info " << probe.driverInfo << "\n";
    }
    snprintf(line, sizeof(line), "surface-modifier 0x%016" PRIx64 "\n", probe.surfaceModifier);
    text << line;
    text << "surfaces-encode-input " << (probe.surfacesEncodeInput ? 1 : 0) << "\n";
    for (const VkVaDecodeProbe& decode : probe.decode) {
        snprintf(line, sizeof(line),
                 "decode %s %u result=%d min=%ux%u max=%ux%u granularity=%ux%u offset-align=%" PRIu64 " size-align=%" PRIu64
                 " dpb-slots=%u active-references=%u flags=0x%x decode-flags=0x%x format-listed=%d interlaced=%d\n",
                 VkVaProfileName(decode.candidate.profile).c_str(), BitsOf(decode.candidate.bitDepth),
                 static_cast<int>(decode.result), decode.minCodedExtent.width, decode.minCodedExtent.height,
                 decode.maxCodedExtent.width, decode.maxCodedExtent.height, decode.pictureAccessGranularity.width,
                 decode.pictureAccessGranularity.height, static_cast<uint64_t>(decode.minBitstreamBufferOffsetAlignment),
                 static_cast<uint64_t>(decode.minBitstreamBufferSizeAlignment), decode.maxDpbSlots,
                 decode.maxActiveReferencePictures, decode.flags, decode.decodeFlags, decode.formatListed ? 1 : 0,
                 decode.interlaced ? 1 : 0);
        text << line;
    }
    return text.str();
}

bool VkVaProbeFromText(const std::string& text, VkVaDeviceProbe* probe, std::string* error) {
    *probe = VkVaDeviceProbe();
    std::istringstream lines(text);
    std::string line;
    int lineNumber = 0;
    auto fail = [&](const std::string& why) {
        *error = "line " + std::to_string(lineNumber) + ": " + why;
        return false;
    };
    while (std::getline(lines, line)) {
        lineNumber++;
        if (line.empty() || (line[0] == '#')) {
            continue;
        }
        std::istringstream words(line);
        std::string keyword;
        words >> keyword;
        std::string rest;
        std::getline(words, rest);
        if (!rest.empty() && (rest[0] == ' ')) {
            rest.erase(0, 1);
        }
        if (keyword == "device") {
            unsigned vendor = 0;
            unsigned device = 0;
            int consumed = 0;
            if (sscanf(rest.c_str(), "%x %x %n", &vendor, &device, &consumed) != 2) {
                return fail("device: vendor and device ids");
            }
            probe->vendorId = vendor;
            probe->deviceId = device;
            probe->deviceName = rest.substr(static_cast<size_t>(consumed));
        } else if (keyword == "driver-name") {
            probe->driverName = rest;
        } else if (keyword == "driver-info") {
            probe->driverInfo = rest;
        } else if (keyword == "surface-modifier") {
            probe->surfaceModifier = strtoull(rest.c_str(), nullptr, 0);
        } else if (keyword == "surfaces-encode-input") {
            probe->surfacesEncodeInput = (rest == "1");
        } else if (keyword == "decode") {
            std::istringstream fields(rest);
            std::string profileName;
            unsigned bits = 0;
            fields >> profileName >> bits;
            const VkVaDecodeCandidate* candidate = nullptr;
            for (const VkVaDecodeCandidate& known : VkVaDecodeCandidates()) {
                if ((VkVaProfileName(known.profile) == profileName) && (known.bitDepth == DepthOf(bits))) {
                    candidate = &known;
                }
            }
            if (candidate == nullptr) {
                return fail("decode: no candidate " + profileName + " " + std::to_string(bits));
            }
            VkVaDecodeProbe decode;
            decode.candidate = *candidate;
            std::string field;
            int found = 0;
            while (fields >> field) {
                const size_t equals = field.find('=');
                if (equals == std::string::npos) {
                    return fail("decode: field " + field);
                }
                const std::string name = field.substr(0, equals);
                const std::string value = field.substr(equals + 1);
                found++;
                if (name == "result") {
                    decode.result = static_cast<VkResult>(atoi(value.c_str()));
                } else if (name == "min") {
                    found = ParseExtent(value, &decode.minCodedExtent) ? found : -100;
                } else if (name == "max") {
                    found = ParseExtent(value, &decode.maxCodedExtent) ? found : -100;
                } else if (name == "granularity") {
                    found = ParseExtent(value, &decode.pictureAccessGranularity) ? found : -100;
                } else if (name == "offset-align") {
                    decode.minBitstreamBufferOffsetAlignment = strtoull(value.c_str(), nullptr, 0);
                } else if (name == "size-align") {
                    decode.minBitstreamBufferSizeAlignment = strtoull(value.c_str(), nullptr, 0);
                } else if (name == "dpb-slots") {
                    decode.maxDpbSlots = static_cast<uint32_t>(strtoul(value.c_str(), nullptr, 0));
                } else if (name == "active-references") {
                    decode.maxActiveReferencePictures = static_cast<uint32_t>(strtoul(value.c_str(), nullptr, 0));
                } else if (name == "flags") {
                    decode.flags = static_cast<VkVideoCapabilityFlagsKHR>(strtoul(value.c_str(), nullptr, 0));
                } else if (name == "decode-flags") {
                    decode.decodeFlags = static_cast<VkVideoDecodeCapabilityFlagsKHR>(strtoul(value.c_str(), nullptr, 0));
                } else if (name == "format-listed") {
                    decode.formatListed = (value == "1");
                } else if (name == "interlaced") {
                    decode.interlaced = (value == "1");
                } else {
                    return fail("decode: unknown field " + name);
                }
            }
            // result, min, max, granularity, offset-align, size-align, dpb-slots, active-references,
            // flags, decode-flags, format-listed and interlaced, each once.
            if (found != 12) {
                return fail("decode: expected 12 fields after the profile and bit depth");
            }
            probe->decode.push_back(decode);
        } else {
            return fail("unknown keyword " + keyword);
        }
    }
    return true;
}

std::string VkVaCapabilitiesToText(const VkVaCapabilities& caps) {
    std::ostringstream text;
    text << "vendor " << caps.vendor << "\n";
    text << "max-surface " << caps.maxSurfaceWidth << "x" << caps.maxSurfaceHeight << "\n";
    text << "image-formats";
    for (const VAImageFormat& format : caps.imageFormats) {
        text << " " << FourccName(format.fourcc);
    }
    text << "\n";
    for (const VkVaProfileCaps& config : caps.configs) {
        char line[256];
        snprintf(line, sizeof(line), "config %s %s rt=0x%x min=%ux%u max=%ux%u surfaces=", VkVaProfileName(config.profile).c_str(),
                 (config.entrypoint == VAEntrypointVLD) ? "VLD" : std::to_string(config.entrypoint).c_str(), config.rtFormats,
                 config.minWidth, config.minHeight, config.maxWidth, config.maxHeight);
        text << line;
        for (size_t i = 0; i < config.fourccs.size(); i++) {
            snprintf(line, sizeof(line), "%s0x%x:%s", (i > 0) ? "," : "", config.fourccs[i].first,
                     FourccName(config.fourccs[i].second).c_str());
            text << line;
        }
        text << "\n";
    }
    return text.str();
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
