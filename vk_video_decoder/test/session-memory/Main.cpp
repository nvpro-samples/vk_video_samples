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
 * vk-video-session-memory: the memory a decode session asks for, by codec, profile, picture size and
 * DPB slots.
 *
 * For each profile the device decodes, the tool creates a session at each size of a list and at the
 * device's largest size for the profile, with the DPB slots the decoder gives that codec's sessions
 * and with fewer, reads vkGetVideoSessionMemoryRequirementsKHR and destroys the session. It binds no
 * memory and decodes nothing. One line per session:
 *
 *   <codec> <profile> <width>x<height> slots=<n> bindings=<n> bytes=<sum of the requirements' sizes>
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkVSCommon.h"
#include "VkVideoCore/VkVideoCoreProfile.h"
#include "VkVideoCore/VulkanVideoCapabilities.h"

namespace {

struct ProfileCase {
    const char* name;
    VkVideoCodecOperationFlagBitsKHR codec;
    VkVideoComponentBitDepthFlagsKHR bitDepth;
    uint32_t profileIdc;
    VkVideoDecodeH264PictureLayoutFlagBitsKHR h264Layout;
    // The DPB slots the decoder gives the codec's sessions, and a smaller count a stream may need.
    uint32_t sessionSlots;
    uint32_t streamSlots;
};

const ProfileCase kProfiles[] = {
    {"h264-high", VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
     STD_VIDEO_H264_PROFILE_IDC_HIGH, VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR, 17, 5},
    {"h264-high-interlaced", VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
     STD_VIDEO_H264_PROFILE_IDC_HIGH, VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_INTERLACED_INTERLEAVED_LINES_BIT_KHR, 17, 5},
    {"h265-main", VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
     STD_VIDEO_H265_PROFILE_IDC_MAIN, VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR, 16, 6},
    {"h265-main10", VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR,
     STD_VIDEO_H265_PROFILE_IDC_MAIN_10, VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR, 16, 6},
    {"av1-main", VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, STD_VIDEO_AV1_PROFILE_MAIN,
     VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR, 9, 9},
    {"av1-main-10bit", VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR,
     STD_VIDEO_AV1_PROFILE_MAIN, VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR, 9, 9},
    {"vp9-profile0", VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, STD_VIDEO_VP9_PROFILE_0,
     VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR, 9, 9},
    {"vp9-profile2", VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR, STD_VIDEO_VP9_PROFILE_2,
     VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR, 9, 9},
};

// 4096x2304 is the least size of the decoder's VP9 and AV1 sessions.
const VkExtent2D kSizes[] = {{352, 288}, {1280, 720}, {1920, 1088}, {3840, 2160}, {4096, 2304}};

// Creates a session, reads its memory requirements and destroys it. Returns false when the session
// cannot be created.
bool MeasureSession(const VulkanDeviceContext& vkDevCtx, const VkVideoCoreProfile& profile, VkFormat pictureFormat,
                    VkFormat referenceFormat, VkExtent2D extent, uint32_t slots, uint32_t maxActiveReferences,
                    uint32_t* pBindingCount, VkDeviceSize* pBytes) {
    static const VkExtensionProperties kStdHeaderVersions[] = {
        {VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_EXTENSION_NAME, VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_SPEC_VERSION},
        {VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_EXTENSION_NAME, VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_SPEC_VERSION},
        {VK_STD_VULKAN_VIDEO_CODEC_AV1_DECODE_EXTENSION_NAME, VK_STD_VULKAN_VIDEO_CODEC_AV1_DECODE_SPEC_VERSION},
        {VK_STD_VULKAN_VIDEO_CODEC_VP9_DECODE_EXTENSION_NAME, VK_STD_VULKAN_VIDEO_CODEC_VP9_DECODE_SPEC_VERSION},
    };
    const VkExtensionProperties* pStdHeaderVersion = nullptr;
    switch (profile.GetProfile()->videoCodecOperation) {
        case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
            pStdHeaderVersion = &kStdHeaderVersions[0];
            break;
        case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
            pStdHeaderVersion = &kStdHeaderVersions[1];
            break;
        case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
            pStdHeaderVersion = &kStdHeaderVersions[2];
            break;
        default:
            pStdHeaderVersion = &kStdHeaderVersions[3];
            break;
    }

    VkVideoSessionCreateInfoKHR createInfo = {VK_STRUCTURE_TYPE_VIDEO_SESSION_CREATE_INFO_KHR};
    createInfo.queueFamilyIndex = vkDevCtx.GetVideoDecodeQueueFamilyIdx();
    createInfo.pVideoProfile = profile.GetProfile();
    createInfo.pictureFormat = pictureFormat;
    createInfo.maxCodedExtent = extent;
    createInfo.referencePictureFormat = referenceFormat;
    createInfo.maxDpbSlots = slots;
    createInfo.maxActiveReferencePictures = maxActiveReferences;
    createInfo.pStdHeaderVersion = pStdHeaderVersion;

    VkVideoSessionKHR session = VK_NULL_HANDLE;
    if (vkDevCtx.CreateVideoSessionKHR(vkDevCtx, &createInfo, nullptr, &session) != VK_SUCCESS) {
        return false;
    }
    uint32_t count = 0;
    vkDevCtx.GetVideoSessionMemoryRequirementsKHR(vkDevCtx, session, &count, nullptr);
    std::vector<VkVideoSessionMemoryRequirementsKHR> requirements(count);
    for (auto& requirement : requirements) {
        requirement.sType = VK_STRUCTURE_TYPE_VIDEO_SESSION_MEMORY_REQUIREMENTS_KHR;
    }
    vkDevCtx.GetVideoSessionMemoryRequirementsKHR(vkDevCtx, session, &count, requirements.data());
    VkDeviceSize bytes = 0;
    for (const auto& requirement : requirements) {
        bytes += requirement.memoryRequirements.size;
    }
    vkDevCtx.DestroyVideoSessionKHR(vkDevCtx, session, nullptr);
    *pBindingCount = count;
    *pBytes = bytes;
    return true;
}

}  // namespace

int main(int argc, const char** argv) {
    int32_t deviceId = -1;
    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "--deviceID") == 0) && (i + 1 < argc)) {
            deviceId = static_cast<int32_t>(strtol(argv[++i], nullptr, 0));
        } else {
            fprintf(stderr, "Usage: %s [--deviceID <PCI device ID>]\n", argv[0]);
            return EXIT_FAILURE;
        }
    }

    VulkanDeviceContext vkDevCtx;
    VkResult result = vkDevCtx.InitVulkanDecoderDevice("vk-video-session-memory");
    if (result != VK_SUCCESS) {
        fprintf(stderr, "No Vulkan instance: %d\n", result);
        return IsVideoUnsupportedResult(result) ? VVS_EXIT_UNSUPPORTED : EXIT_FAILURE;
    }
    const vk::DeviceUuidUtils noUuid;
    result = vkDevCtx.InitPhysicalDevice(deviceId, noUuid, VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_TRANSFER_BIT, nullptr,
                                         VK_QUEUE_VIDEO_DECODE_BIT_KHR);
    if (result != VK_SUCCESS) {
        fprintf(stderr, "No device with a decode queue: %d\n", result);
        return VVS_EXIT_UNSUPPORTED;
    }
    result =
        vkDevCtx.CreateVulkanDevice(1, 0,
                                    VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR | VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR |
                                        VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR | VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR,
                                    (vkDevCtx.GetVideoDecodeQueueFlag() & VK_QUEUE_TRANSFER_BIT) == 0, false, false, false);
    if (result != VK_SUCCESS) {
        fprintf(stderr, "No device: %d\n", result);
        return EXIT_FAILURE;
    }

    int failures = 0;
    for (const ProfileCase& profileCase : kProfiles) {
        const VkVideoCoreProfile profile(profileCase.codec, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, profileCase.bitDepth,
                                         profileCase.bitDepth, profileCase.profileIdc, profileCase.h264Layout);
        VkVideoCapabilitiesKHR capabilities;
        VkVideoDecodeCapabilitiesKHR decodeCapabilities;
        if (VulkanVideoCapabilities::GetVideoDecodeCapabilities(&vkDevCtx, profile, capabilities, decodeCapabilities) !=
            VK_SUCCESS) {
            printf("%s not decoded by the device\n", profileCase.name);
            continue;
        }
        VkFormat pictureFormat = VK_FORMAT_UNDEFINED;
        VkFormat referenceFormat = VK_FORMAT_UNDEFINED;
        if (VulkanVideoCapabilities::GetSupportedVideoFormats(&vkDevCtx, profile, decodeCapabilities.flags, pictureFormat,
                                                              referenceFormat) != VK_SUCCESS) {
            printf("%s has no picture format\n", profileCase.name);
            failures++;
            continue;
        }

        std::vector<VkExtent2D> sizes;
        for (const VkExtent2D& size : kSizes) {
            if ((size.width <= capabilities.maxCodedExtent.width) && (size.height <= capabilities.maxCodedExtent.height)) {
                sizes.push_back(size);
            }
        }
        sizes.push_back(capabilities.maxCodedExtent);

        const uint32_t slotCounts[] = {profileCase.streamSlots, profileCase.sessionSlots};
        for (const VkExtent2D& size : sizes) {
            for (uint32_t s = 0; s < 2; s++) {
                if ((s == 1) && (slotCounts[0] == slotCounts[1])) {
                    continue;
                }
                const uint32_t slots = std::min(slotCounts[s], capabilities.maxDpbSlots);
                const uint32_t maxActive = (profileCase.h264Layout != VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR)
                                               ? capabilities.maxActiveReferencePictures
                                               : std::min(std::min(slots, 16u), capabilities.maxActiveReferencePictures);
                uint32_t bindings = 0;
                VkDeviceSize bytes = 0;
                if (!MeasureSession(vkDevCtx, profile, pictureFormat, referenceFormat, size, slots, maxActive, &bindings, &bytes)) {
                    printf("%s %ux%u slots=%u session not created\n", profileCase.name, size.width, size.height, slots);
                    failures++;
                    continue;
                }
                printf("%s %ux%u slots=%u bindings=%u bytes=%llu (%.2f MiB)\n", profileCase.name, size.width, size.height, slots,
                       bindings, static_cast<unsigned long long>(bytes), static_cast<double>(bytes) / (1024.0 * 1024.0));
            }
        }
    }
    return (failures == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
