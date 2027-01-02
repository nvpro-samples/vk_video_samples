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
 * VkVideoEncodeContext.h: an encode context, which encodes the pictures a producer describes in
 * encode packets (VkVideoEncodePacket.h) on a device's video encode queue.
 *
 * The context owns what the encode of a sequence needs on the device: the video session, the
 * session parameters made from the packets' parameter sets (one object per parameter-set identity
 * and quality level), the DPB images, the DPB slots (the slot mapper's encode entry,
 * vkvideo_dpb/vvs_dpb_map.h), the rate-control state and the bitstream buffers. Per packet it maps
 * the reference state to slots, records the encode with its rate-control commands and its feedback
 * query, and submits it. The output of a picture is the packet's prefix units, the implementation's
 * coded picture and the packet's suffix units, with the implementation's encoded parameter sets in
 * place of each ParameterSets unit.
 *
 * Picture resources carry the size of the picture's image data: the coded size less the right and
 * bottom cropping of the parameter sets (H.264 frame cropping, H.265 conformance window), and the
 * frame size for AV1.
 *
 * A packet's quantization delta map becomes a linear map image the host writes, one per picture in
 * flight, at the device's texel size; the session takes such maps when the device offers them, and
 * its parameters objects are created compatible with them. A packet's intra refresh codes its
 * picture with per-picture-partition intra refresh, and a reference coded at the previous index of
 * the same cycle limits prediction to its refreshed regions (VkVideoReferenceIntraRefreshInfoKHR).
 *
 * An H.265 packet whose nal_unit_type is a leading picture's (RADL, RASL) gets that type in the NAL
 * unit headers of the implementation's slice segments: Vulkan cannot ask the implementation for
 * one, which writes them as trailing pictures, and a leading picture's slice segment header has
 * the syntax of a trailing picture's.
 *
 * The caller owns the input pictures: images of the input format Configure reports, created for the
 * profile it reports or profile-independent, usable on the encode queue's family, written before
 * the picture is submitted (complete on the host, or signaled through the input's semaphore) and
 * kept until GetFeedback returns the picture, or until the encode completes when the input's holder
 * keeps them. The encode leaves the input in VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR; when it has read
 * the input it signals the context's timeline and the input's signal semaphore, when there is one.
 *
 * A context is used from one thread at a time. It makes no VA-API call.
 */

#ifndef VK_VIDEO_ENCODE_CONTEXT_H_
#define VK_VIDEO_ENCODE_CONTEXT_H_

#include <cstdint>
#include <memory>
#include <vector>

#include "VkCodecUtils/VkVideoRefCountBase.h"
#include "vkvideo_encoder/VkVideoEncodePacket.h"

class VulkanDeviceContext;

namespace vk {
namespace video {
namespace enc {

// What the caller needs to create input pictures for a format.
struct EncodeConfiguration {
    VkFormat inputFormat = VK_FORMAT_UNDEFINED;
    // The encode profile, valid until the next Configure.
    const VkVideoProfileInfoKHR* pProfile = nullptr;
    // The smallest input extent: the format's coded extent rounded up to the picture access
    // granularity.
    VkExtent2D inputExtent = {};
    // Quantization delta maps (EncodePacket::deltaMap): whether the device codes a picture with one, and
    // the range of a texel's delta. Without them a packet with a map is refused.
    bool deltaMap = false;
    int32_t minDelta = 0;
    int32_t maxDelta = 0;
    // Intra refresh (EncodePacket::intraRefresh): the session's mode, per picture partition where the
    // device offers it, else by rows of blocks (BLOCK_ROW_BASED, the implementation's regions); the longest
    // cycle, 0 when the device offers neither; and, per picture partition, the height of the codec's
    // largest coding block (an AV1 superblock). When the device's refresh regions are rectangular a cycle
    // has at most one region per row of such blocks in the picture (VUIDs 10848, 10854; an AV1 tile row is
    // whole superblocks); 0 when they need not be, and in the block-based mode.
    VkVideoEncodeIntraRefreshModeFlagBitsKHR intraRefreshMode = VK_VIDEO_ENCODE_INTRA_REFRESH_MODE_NONE_KHR;
    uint32_t maxIntraRefreshCycle = 0;
    uint32_t intraRefreshRowHeight = 0;
};

// A semaphore an encode waits for before it reads its input.
struct EncodeInputWait {
    VkSemaphore semaphore = VK_NULL_HANDLE;
    uint64_t value = 0;
};

// An input picture: an image of the configured input format in layout, and a view of its one array
// layer baseArrayLayer.
struct EncodeInputPicture {
    VkImage image = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    // The image's size. A picture is refused when it is larger: its coded size less the right and bottom
    // cropping, the frame size for AV1.
    VkExtent2D extent = {};
    uint32_t baseArrayLayer = 0;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    // The layout the encode reads the input in: VIDEO_ENCODE_SRC, or GENERAL on a device with
    // unifiedImageLayoutsVideo enabled. An input already in it stays in it, so the encode only reads
    // the image and the caller may record the encode as a read; another layout is a transition, which
    // writes the image.
    VkImageLayout readLayout = VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR;
    // The semaphores the encode waits for at the video encode stage before it reads the input, each
    // with its value when it is a timeline semaphore; empty when the caller's accesses are complete.
    // An entry with VK_NULL_HANDLE is skipped. The caller keeps the semaphores until the encode
    // completes, through holder when it does not keep them itself.
    std::vector<EncodeInputWait> waits;
    // A semaphore the encode signals when it completes, which is when it no longer reads the input,
    // with its value when it is a timeline semaphore (above the semaphore's value and the values of
    // its pending signals); VK_NULL_HANDLE for none. A caller that shares the input with other users
    // records the encode's access of it with this semaphore. A refused picture does not signal it.
    VkSemaphore signalSemaphore = VK_NULL_HANDLE;
    uint64_t signalValue = 0;
    // An owner of the image and the view, which the context holds from the submission until the
    // encode completes (GetFeedback, or the context's destruction), so the caller may release the
    // input while the encode reads it; null when the caller keeps the input itself. A refused picture
    // does not hold it.
    std::shared_ptr<const void> holder;
};

// A submitted picture: the id that names it to GetFeedback. The caller learns that the encode no
// longer reads the input from the input's signal semaphore (EncodeInputPicture::signalSemaphore).
struct EncodeSubmission {
    uint64_t pictureId = 0;
};

struct EncodeFeedback {
    // The encode's status: VK_QUERY_RESULT_STATUS_COMPLETE_KHR, or the error status it ended with.
    VkQueryResultStatusKHR status = VK_QUERY_RESULT_STATUS_NOT_READY_KHR;
    // The coded picture as it goes into the stream: prefix units, the implementation's output, suffix
    // units. Empty unless the status is complete.
    std::vector<uint8_t> bytes;
    // The implementation's part of bytes, which starts at prefixBytes.
    uint32_t prefixBytes = 0;
    uint32_t codedBytes = 0;
    // The filler after the implementation's part (EncodeRateControl::fillerData), before the suffix units.
    uint32_t fillerBytes = 0;
};

class IEncodeContext : public VkVideoRefCountBase {
   public:
    // Creates the session and the DPB for the format, or keeps them when it is the configured format;
    // a new session starts with a reset. Pictures in flight complete first. SubmitPicture configures
    // for its packet's format by itself.
    // VK_ERROR_VIDEO_PROFILE_OPERATION_NOT_SUPPORTED_KHR and the other profile errors of
    // vkGetPhysicalDeviceVideoCapabilitiesKHR: the device has no encode for the format's profile.
    // VK_ERROR_FORMAT_NOT_SUPPORTED: no input or DPB format for it, or its extent, slots or references
    // exceed the device's.
    virtual VkResult Configure(const EncodeFormat& format, EncodeConfiguration* configuration) = 0;

    // Records and submits the encode of a packet's picture.
    // The slot mapper's errors: VK_ERROR_FORMAT_NOT_SUPPORTED for a reference the context holds no
    // picture of, VK_ERROR_TOO_MANY_OBJECTS for a reference state that leaves no slot free for the
    // setup, VK_ERROR_VALIDATION_FAILED for a malformed state. VK_ERROR_FEATURE_NOT_PRESENT: a
    // quantization delta map or intra refresh the configuration does not offer.
    // VK_ERROR_FORMAT_NOT_SUPPORTED also for a picture that is empty or larger than its format's coded
    // extent or the input image, which the context finds before it configures for the packet's format,
    // and for an AV1 picture smaller than the coded extent on a device that codes no other size.
    // A refused packet of the configured format changes nothing. One of another format can end the
    // session, and the pictures it keeps, before it is refused for another reason than an empty or too
    // large picture.
    virtual VkResult SubmitPicture(const EncodePacket& packet, const EncodeInputPicture& input, EncodeSubmission* submission) = 0;

    // Waits for the picture's encode, up to timeoutNs, and returns its output once. VK_TIMEOUT when
    // it is not complete: the picture can be asked for again. VK_ERROR_UNKNOWN for an id the context
    // does not hold.
    virtual VkResult GetFeedback(uint64_t pictureId, uint64_t timeoutNs, EncodeFeedback* feedback) = 0;
};

// An encode context on queue 0 of the device context's video encode family, with its timeline
// semaphore. The device context outlives it.
VkResult CreateEncodeContext(const VulkanDeviceContext* deviceContext, VkSharedBaseObj<IEncodeContext>& context);

}  // namespace enc
}  // namespace video
}  // namespace vk

#endif  // VK_VIDEO_ENCODE_CONTEXT_H_
