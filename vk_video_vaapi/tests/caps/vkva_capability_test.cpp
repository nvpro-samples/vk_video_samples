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
 * vkva-capability-test <devices directory>: the VA configurations the driver makes of a Vulkan
 * device's probe (VkVaCapabilityModel.h), device-free.
 *
 *  - Each recorded probe, <gpu>.probe.txt (vkva-device-probe on that GPU), reads back to the same
 *    text and translates to exactly its <gpu>.caps.txt. A directory with no recorded probe fails.
 *  - Constructed probes: a device that decodes nothing offers nothing; a codec whose surface format
 *    the video format query does not list is not offered; H.265 Main 10 lists the 8-bit RT format
 *    only when the device decodes 8-bit Main; a profile's size limits are those every bit depth
 *    decodes; a profile with no translator is not offered; damaged text is refused.
 */

#if VA_API_SUPPORT

#include <dirent.h>

#include <algorithm>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "VkVaCapabilityModel.h"
#include "VkVaDecode.h"
#include "VkVaDriver.h"
#include "VkVaPixelLayout.h"

using namespace vk::video::vaapi;

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what.c_str());
        g_failures++;
    }
}

bool HasTranslator(VAProfile profile) { return VkVaDecodeTranslator::Create(profile) != nullptr; }

std::string ReadFile(const std::string& path) {
    std::ifstream file(path);
    std::stringstream text;
    text << file.rdbuf();
    return text.str();
}

// The entry of a profile in caps, or null. The entry lives in caps, so caps must outlive the pointer:
// the overload for a temporary is deleted.
const VkVaProfileCaps* Find(const VkVaCapabilities& caps, VAProfile profile) {
    for (const VkVaProfileCaps& config : caps.configs) {
        if (config.profile == profile) {
            return &config;
        }
    }
    return nullptr;
}
const VkVaProfileCaps* Find(VkVaCapabilities&& caps, VAProfile profile) = delete;

// A probe of a device that decodes every candidate at 64x64 to 4096x4096.
VkVaDeviceProbe FullProbe() {
    VkVaDeviceProbe probe;
    probe.deviceName = "Constructed GPU";
    probe.driverName = "test";
    probe.vendorId = 0x1234;
    for (const VkVaDecodeCandidate& candidate : VkVaDecodeCandidates()) {
        VkVaDecodeProbe decode;
        decode.candidate = candidate;
        decode.result = VK_SUCCESS;
        decode.minCodedExtent = {64, 64};
        decode.maxCodedExtent = {4096, 4096};
        decode.pictureAccessGranularity = {16, 16};
        decode.minBitstreamBufferOffsetAlignment = 256;
        decode.minBitstreamBufferSizeAlignment = 256;
        decode.maxDpbSlots = 17;
        decode.maxActiveReferencePictures = 16;
        decode.formatListed = true;
        probe.decode.push_back(decode);
    }
    return probe;
}

VkVaDecodeProbe* FindMutable(VkVaDeviceProbe& probe, VAProfile profile, VkVideoComponentBitDepthFlagsKHR depth) {
    for (VkVaDecodeProbe& decode : probe.decode) {
        if ((decode.candidate.profile == profile) && (decode.candidate.bitDepth == depth)) {
            return &decode;
        }
    }
    return nullptr;
}

void SurfaceStorage() {
    VkVaSurfaceCaps native;
    native.usable = true;
    VkVaSurfaceRequest request;
    Check(native.AcceptsTiling(VK_IMAGE_TILING_OPTIMAL) && !native.AcceptsTiling(VK_IMAGE_TILING_LINEAR),
          "private images need optimal video tiling");
    Check(!native.Shared() && native.CheckRequest(request, false) == VA_STATUS_SUCCESS, "VA-owned private image");
    Check(native.MemoryTypes(VAEntrypointVLD, true) == VA_SURFACE_ATTRIB_MEM_TYPE_VA, "no linear decode target");
    Check(native.MemoryTypes(VAEntrypointVideoProc, true) & VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME,
          "linear input without any exportable image modifier");
    request.memoryType = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
    Check(native.CheckRequest(request, false) == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE, "no DMA-BUF extension");
    Check(native.CheckRequest(request, true) == VA_STATUS_SUCCESS, "legacy buffer copy remains available");
    request.memoryType = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    Check(native.CheckRequest(request, true) == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE, "no image import");
    VkVaSurfaceCaps importOnly = native;
    importOnly.importable = true;
    Check(importOnly.Shared() && importOnly.CheckRequest(request, false) == VA_STATUS_SUCCESS, "import-only image");
    request.memoryType = VA_SURFACE_ATTRIB_MEM_TYPE_VA;
    request.usageHint = VA_SURFACE_ATTRIB_USAGE_HINT_EXPORT;
    Check(importOnly.CheckRequest(request, true) == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE, "no private export");
    VkVaSurfaceCaps linear = native;
    linear.modifier = 0;
    Check(linear.Shared() && linear.CheckRequest(request, false) == VA_STATUS_SUCCESS, "zero is a valid modifier");
    uint64_t modifiers[] = {1, 0};
    VADRMFormatModifierList lists[] = {{2, modifiers}, {1, modifiers}};
    request.modifiers = lists;
    Check(linear.CheckRequest(request, true) == VA_STATUS_SUCCESS, "chosen modifier in the first list");
    request.externalIndex = 1;
    Check(linear.CheckRequest(request, true) == VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE, "chosen modifier absent in second list");
    lists[1].modifiers = nullptr;
    Check(linear.CheckRequest(request, true) == VA_STATUS_ERROR_INVALID_PARAMETER, "missing modifier array");
    request.memoryType = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME;
    Check(linear.CheckRequest(request, true) == VA_STATUS_ERROR_INVALID_PARAMETER, "modifier list on import");

    VkVaDeviceProbe probe;
    probe.vendorId = 0x10de;
    probe.deviceId = 0x2e12;
    for (const char* version : {"580.196.07", "580.196.11"}) {
        probe.driverInfo = version;
        for (const VAProfile profile : {VkVaProfileH264High10, VkVaProfileH264High422, VAProfileHEVCMain10, VAProfileHEVCMain422_10,
                                        VAProfileHEVCMain444_10}) {
            Check(!VkVaSupportsEncode(probe, profile), "encoder of 10-bit samples withheld: " + VkVaProfileName(profile));
        }
        for (const VAProfile profile :
             {VAProfileH264High, VkVaProfileH264High444Predictive, VAProfileHEVCMain, VAProfileHEVCMain444, VAProfileAV1Profile0}) {
            Check(VkVaSupportsEncode(probe, profile), "encoder kept: " + VkVaProfileName(profile));
        }
    }
    probe.deviceId = 0x1234;
    Check(VkVaSupportsEncode(probe, VAProfileHEVCMain10), "other devices on the same driver keep P010");
    probe.deviceId = 0x2e12;
    probe.driverInfo = "test-version";
    Check(VkVaSupportsEncode(probe, VAProfileHEVCMain10), "other driver versions keep P010");
}

void ConstructedProbes() {
    // Every candidate decodes: every profile with a translator is offered, with its RT formats.
    VkVaDeviceProbe full = FullProbe();
    const VkVaCapabilities all = VkVaTranslateCapabilities(full, HasTranslator);
    for (const VkVaDecodeCandidate& candidate : VkVaDecodeCandidates()) {
        const VkVaProfileCaps* config = Find(all, candidate.profile);
        Check((config != nullptr) == HasTranslator(candidate.profile),
              "offered iff translated: " + VkVaProfileName(candidate.profile));
        if (config != nullptr) {
            Check((config->rtFormats & candidate.rtFormat) != 0, "RT format of " + VkVaProfileName(candidate.profile));
            const std::vector<uint32_t> fourccs = VkVaSurfaceFourccs(candidate.rtFormat);
            Check(config->FourccOf(candidate.rtFormat) == fourccs.front(),
                  "default surface layout of " + VkVaProfileName(candidate.profile));
            for (const uint32_t fourcc : fourccs) {
                Check(std::find(config->fourccs.begin(), config->fourccs.end(),
                                std::pair<uint32_t, uint32_t>(candidate.rtFormat, fourcc)) != config->fourccs.end(),
                      "every surface layout of " + VkVaProfileName(candidate.profile));
            }
            Check(config->entrypoint == VAEntrypointVLD, "decode entry point");
        }
    }
    Check(all.maxSurfaceWidth == 4096 && all.maxSurfaceHeight == 4096, "largest surface");
    Check(all.vendor == "Vulkan Video VA-API driver " VKVA_VERSION_STRING " for Constructed GPU (test)",
          "vendor string: " + all.vendor);

    // The PCI id: a PCI device has one, a vendor with a Khronos id or a device with a longer number has none.
    const struct {
        uint32_t vendorId;
        uint32_t deviceId;
        uint32_t pciId;
    } kIds[] = {{0x10de, 0x2c02, 0x10de2c02},
                {0x8086, 0xa780, 0x8086a780},
                {VK_VENDOR_ID_MESA, 0, 0},
                {0x10000, 0xffff, 0},
                {0x10de, 0x10000, 0}};
    for (const auto& ids : kIds) {
        VkVaDeviceProbe probe = FullProbe();
        probe.vendorId = ids.vendorId;
        probe.deviceId = ids.deviceId;
        Check(VkVaTranslateCapabilities(probe, HasTranslator).pciId == ids.pciId,
              "PCI id of vendor " + std::to_string(ids.vendorId) + ", device " + std::to_string(ids.deviceId));
    }

    // A device that decodes nothing offers nothing.
    VkVaDeviceProbe none = FullProbe();
    for (VkVaDecodeProbe& decode : none.decode) {
        decode.result = VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR;
    }
    const VkVaCapabilities nothing = VkVaTranslateCapabilities(none, HasTranslator);
    Check(nothing.configs.empty() && nothing.imageFormats.empty(), "a device that decodes nothing offers nothing");

    // A format the video format query does not list for decode output: not offered.
    VkVaDeviceProbe unlisted = FullProbe();
    FindMutable(unlisted, VAProfileH264High, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR)->formatListed = false;
    const VkVaCapabilities unlistedCaps = VkVaTranslateCapabilities(unlisted, HasTranslator);
    Check(Find(unlistedCaps, VAProfileH264High) == nullptr, "an unlisted format is not offered");

    // H.265 Main 10 lists YUV420 only when 8-bit Main decodes.
    VkVaDeviceProbe main10 = FullProbe();
    FindMutable(main10, VAProfileHEVCMain10, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR)->result =
        VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR;
    const VkVaCapabilities main10Caps = VkVaTranslateCapabilities(main10, HasTranslator);
    const VkVaProfileCaps* tenBit = Find(main10Caps, VAProfileHEVCMain10);
    Check((tenBit != nullptr) && (tenBit->rtFormats == VA_RT_FORMAT_YUV420_10), "Main 10 without 8-bit decode: YUV420_10 only");

    // A profile is offered only with the format it is for. A device without 4:2:2 keeps the 4:4:4 profiles, with
    // their other formats; one without 12 bits keeps the 10-bit profiles; H.264 High 10 needs 10 bits.
    VkVaDeviceProbe no422 = FullProbe();
    for (VkVaDecodeProbe& decode : no422.decode) {
        if (decode.candidate.chroma == VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR) {
            decode.result = VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        }
    }
    const VkVaCapabilities no422Caps = VkVaTranslateCapabilities(no422, HasTranslator);
    Check((Find(no422Caps, VAProfileHEVCMain422_10) == nullptr) && (Find(no422Caps, VAProfileHEVCMain422_12) == nullptr) &&
              (Find(no422Caps, VkVaProfileH264High422) == nullptr),
          "no 4:2:2 decode: no 4:2:2 profile");
    const VkVaProfileCaps* main444 = Find(no422Caps, VAProfileHEVCMain444_10);
    Check((main444 != nullptr) &&
              (main444->rtFormats == (VA_RT_FORMAT_YUV444 | VA_RT_FORMAT_YUV444_10 | VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV420_10)),
          "no 4:2:2 decode: Main 4:4:4 10 keeps its 4:4:4 and 4:2:0 formats");
    VkVaDeviceProbe no10 = FullProbe();
    for (VkVaDecodeProbe& decode : no10.decode) {
        if ((decode.candidate.codec == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) &&
            (decode.candidate.bitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR)) {
            decode.result = VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        }
    }
    const VkVaCapabilities no10Caps = VkVaTranslateCapabilities(no10, HasTranslator);
    Check((Find(no10Caps, VkVaProfileH264High10) == nullptr) && (Find(no10Caps, VAProfileH264High) != nullptr),
          "no 10-bit H.264 decode: no High 10 profile");

    // The size limits of a profile are those every bit depth decodes.
    VkVaDeviceProbe sizes = FullProbe();
    FindMutable(sizes, VAProfileHEVCMain10, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR)->maxCodedExtent = {2048, 1024};
    FindMutable(sizes, VAProfileHEVCMain10, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR)->minCodedExtent = {128, 128};
    const VkVaCapabilities sizeCaps = VkVaTranslateCapabilities(sizes, HasTranslator);
    const VkVaProfileCaps* bounded = Find(sizeCaps, VAProfileHEVCMain10);
    Check((bounded != nullptr) && (bounded->maxWidth == 2048) && (bounded->maxHeight == 1024) && (bounded->minWidth == 128) &&
              (bounded->minHeight == 128),
          "size limits of every bit depth");

    // No translator: not offered, whatever the device decodes.
    const VkVaCapabilities untranslated = VkVaTranslateCapabilities(full, [](VAProfile) { return false; });
    Check(untranslated.configs.empty(), "a profile with no translator is not offered");

    // The text form: a probe reads back to itself; damaged text is refused.
    VkVaDeviceProbe readBack;
    std::string error;
    Check(VkVaProbeFromText(VkVaProbeToText(full), &readBack, &error) && (VkVaProbeToText(readBack) == VkVaProbeToText(full)),
          "constructed probe text round trip: " + error);
    Check(!VkVaProbeFromText("decode H264High 8 result=0 min=1x1\n", &readBack, &error), "a decode line with missing fields");
    Check(!VkVaProbeFromText("decode H264High 9 result=0\n", &readBack, &error), "a bit depth with no candidate");
    Check(!VkVaProbeFromText("surprise 1\n", &readBack, &error), "an unknown keyword");
}

// A device may encode formats and sizes it does not decode: its capabilities then cover both, each image format
// once.
void EncodeFormats() {
    VkVaDeviceProbe probe = FullProbe();
    for (VkVaDecodeProbe& decode : probe.decode) {
        if (decode.candidate.rtFormat != VA_RT_FORMAT_YUV420) {
            decode.result = VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        }
    }
    VkVaCapabilities caps = VkVaTranslateCapabilities(probe, HasTranslator);
    const auto listed = [&caps](uint32_t fourcc) {
        return std::count_if(caps.imageFormats.begin(), caps.imageFormats.end(),
                             [&](const VAImageFormat& format) { return format.fourcc == fourcc; });
    };
    Check((listed(VA_FOURCC_NV12) == 1) && (listed(VA_FOURCC_444P) == 0), "image formats of a 4:2:0 decoder");

    VkVaProfileCaps encode;
    encode.profile = VAProfileHEVCMain444;
    encode.entrypoint = VAEntrypointEncSlice;
    encode.rtFormats = VA_RT_FORMAT_YUV420 | VA_RT_FORMAT_YUV444;
    encode.maxWidth = 8192;
    encode.maxHeight = 2048;
    const size_t configs = caps.configs.size();
    VkVaAddEncodeCaps(encode, &caps);
    encode.entrypoint = VAEntrypointEncSliceLP;
    VkVaAddEncodeCaps(encode, &caps);
    for (const VkVaVideoFormat& video : kVkVaVideoFormats) {
        for (const VAImageFormat& format : VkVaImageFormats(video.rtFormat)) {
            Check(listed(format.fourcc) == ((encode.rtFormats & video.rtFormat) ? 1 : 0),
                  "the image formats of the encoder's surfaces, each once: " + std::to_string(format.fourcc));
        }
    }
    Check((caps.maxSurfaceWidth == 8192) && (caps.maxSurfaceHeight == 4096), "surfaces of the largest decoded or encoded size");
    Check((caps.configs.size() == configs + 2) && (caps.configs.back().entrypoint == VAEntrypointEncSliceLP),
          "both encode configurations follow the decode ones");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <devices directory>\n", argv[0]);
        return 2;
    }
    SurfaceStorage();
    ConstructedProbes();
    EncodeFormats();

    // Each recorded device: its probe and golden capabilities.
    std::vector<std::string> probes;
    if (DIR* dir = opendir(argv[1])) {
        while (const dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            const std::string suffix = ".probe.txt";
            if ((name.size() > suffix.size()) && (name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0)) {
                probes.push_back(name.substr(0, name.size() - suffix.size()));
            }
        }
        closedir(dir);
    }
    std::sort(probes.begin(), probes.end());
    Check(!probes.empty(), std::string("no recorded device probe in ") + argv[1]);
    for (const std::string& device : probes) {
        const std::string base = std::string(argv[1]) + "/" + device;
        const std::string text = ReadFile(base + ".probe.txt");
        VkVaDeviceProbe probe;
        std::string error;
        if (!VkVaProbeFromText(text, &probe, &error)) {
            Check(false, device + ".probe.txt: " + error);
            continue;
        }
        Check(VkVaProbeToText(probe) == text, device + ": the probe reads back to its text");
        const std::string expected = ReadFile(base + ".caps.txt");
        const std::string actual = VkVaCapabilitiesToText(VkVaTranslateCapabilities(probe, HasTranslator));
        Check(actual == expected, device + ": capabilities differ from " + device + ".caps.txt:\n" + actual);
        printf("%s: %zu decode candidates, capabilities as recorded\n", device.c_str(), probe.decode.size());
    }
    printf("%s (%d failures)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}

#endif  // VA_API_SUPPORT
