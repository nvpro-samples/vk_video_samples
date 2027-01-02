/*
* Copyright 2020 NVIDIA Corporation.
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

#include <algorithm>
#include <chrono>
#include <iostream>
#ifdef __linux__
#include <unistd.h>
#endif

#include "VkVideoCore/VulkanVideoCapabilities.h"
#include "VkVideoDecoder/VkVideoDecoder.h"
#include "VkVideoDecoder/VkVideoDecoderLinearOutputPath.h"
#include "nvidia_utils/vulkan/ycbcrvkinfo.h"
#include "VkCodecUtils/VkDrmFormatModifierUtils.h"
#include "VkCodecUtils/VulkanVideoDriverQuirks.h"
#include "Logger.h"

#undef max
#undef min

#define GPU_ALIGN(x) (((x) + 0xff) & ~0xff)

const uint64_t gFenceTimeout = 100 * 1000 * 1000 /* 100 mSec */;
const uint64_t gLongTimeout  = 1000 * 1000 * 1000 /* 1000 mSec */;
// A context's decodes in flight that have not finished within this time are reported as lost.
const uint64_t gOwnWorkTimeout = 10ULL * 1000 * 1000 * 1000;

const char* VkVideoDecoder::GetVideoCodecString(VkVideoCodecOperationFlagBitsKHR codec)
{
    static struct {
        VkVideoCodecOperationFlagBitsKHR eCodec;
        const char* name;
    } aCodecName[] = {
        { VK_VIDEO_CODEC_OPERATION_NONE_KHR, "None" },
        { VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, "AVC/H.264" },
        { VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, "H.265/HEVC" },
        { VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, "VP9" },
        { VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, "AV1" },
    };

    for (unsigned i = 0; i < sizeof(aCodecName) / sizeof(aCodecName[0]); i++) {
        if (codec == aCodecName[i].eCodec) {
            return aCodecName[i].name;
        }
    }

    return "Unknown";
}

const char* VkVideoDecoder::GetVideoChromaFormatString(VkVideoChromaSubsamplingFlagBitsKHR chromaFormat)
{

    switch (chromaFormat) {
    case VK_VIDEO_CHROMA_SUBSAMPLING_MONOCHROME_BIT_KHR:
        return "YCbCr 400 (Monochrome)";
    case VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR:
        return "YCbCr 420";
    case VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR:
        return "YCbCr 422";
    case VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR:
        return "YCbCr 444";
    default:
        assert(!"Unknown Chroma sub-sampled format");
    };

    return "Unknown";
}

/* Callback function to be registered for getting a callback when decoding of
 * sequence starts. Return value from HandleVideoSequence() are interpreted as :
 *  0: fail, 1: suceeded, > 1: override dpb size of parser (set by
 * nvVideoParseParameters::ulMaxNumDecodeSurfaces while creating parser)
 */
VkVideoDecoder::SessionSize VkVideoDecoder::GetSessionSize(VkVideoCodecOperationFlagBitsKHR codec, const VkExtent3D& pictureExtent,
                                                         uint32_t streamDpbSlots, const VkVideoCapabilitiesKHR& capabilities)
{
    SessionSize size = {};
    uint32_t blockSize = 1;
    uint32_t codecDpbSlots = 0;
    VkExtent2D minExtent = {};
    switch (codec) {
        case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
            // The SPS's max_num_ref_frames and the current picture, which the parser and a VA-API
            // client give; without it, MaxDpbFrames at its most (16, A.3.1) and the current picture.
            blockSize = 16;
            codecDpbSlots = (streamDpbSlots != 0) ? streamDpbSlots : 16 + 1;
            break;
        case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
            // The session's memory does not depend on the slot count: the codec's most.
            blockSize = 64;
            codecDpbSlots = STD_VIDEO_H265_MAX_DPB_SIZE;
            break;
        case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
            codecDpbSlots = STD_VIDEO_AV1_NUM_REF_FRAMES + 1;
            minExtent = MinFrameSizedSessionExtent;
            break;
        case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
            codecDpbSlots = STD_VIDEO_VP9_NUM_REF_FRAMES + 1;
            minExtent = MinFrameSizedSessionExtent;
            break;
        default:
            break;
    }
    size.maxCodedExtent.width = std::min(std::max(vk::alignedSize(pictureExtent.width, blockSize), minExtent.width),
                                         capabilities.maxCodedExtent.width);
    size.maxCodedExtent.height = std::min(std::max(vk::alignedSize(pictureExtent.height, blockSize), minExtent.height),
                                          capabilities.maxCodedExtent.height);
    size.maxDpbSlots = std::min(codecDpbSlots, capabilities.maxDpbSlots);
    return size;
}

int32_t VkVideoDecoder::StartVideoSequence(VkParserDetectedVideoFormat* pVideoFormat)
{
    m_videoSequenceResult = VK_SUCCESS;
    m_driverQuirks = VulkanVideoDriverQuirks::Query(m_vkDevCtx);

    const bool testUseLargestSurfaceExtent = false;
    // Assume 4k content for testing surfaces
    const uint32_t surfaceMinWidthExtent  = 4096;
    const uint32_t surfaceMinHeightExtent = 4096;

    m_codedExtent.width  = pVideoFormat->coded_width;
    m_codedExtent.height = pVideoFormat->coded_height;

    // Width and height of the image surface
    VkExtent3D imageExtent = VkExtent3D { std::max((uint32_t)(pVideoFormat->display_area.right  - pVideoFormat->display_area.left), pVideoFormat->coded_width),
                                          std::max((uint32_t)(pVideoFormat->display_area.bottom - pVideoFormat->display_area.top),  pVideoFormat->coded_height),
                                          1};

    // If we are testing content with different sizes against max sized surface vs. images dynamic resize
    // then set the imageExtent to the max surface size selected.
    if (testUseLargestSurfaceExtent) {
        imageExtent = { std::max(surfaceMinWidthExtent,  imageExtent.width),
                        std::max(surfaceMinHeightExtent, imageExtent.height),
                        1};
    }

#if !defined(VK_VIDEO_NO_STDOUT_INFO)
    LOG_S_INFO << "Video Input Information" << std::endl
              << "\tCodec        : " << GetVideoCodecString(pVideoFormat->codec) << std::endl
              << "\tFrame rate   : " << pVideoFormat->frame_rate.numerator << "/" << pVideoFormat->frame_rate.denominator << " = "
              << ((pVideoFormat->frame_rate.denominator != 0) ? (1.0 * pVideoFormat->frame_rate.numerator / pVideoFormat->frame_rate.denominator) : 0.0) << " fps" << std::endl
              << "\tSequence     : " << (pVideoFormat->progressive_sequence ? "Progressive" : "Interlaced") << std::endl
              << "\tCoded size   : [" << m_codedExtent.width << ", " << m_codedExtent.height << "]" << std::endl
              << "\tDisplay area : [" << pVideoFormat->display_area.left << ", " << pVideoFormat->display_area.top << ", "
              << pVideoFormat->display_area.right << ", " << pVideoFormat->display_area.bottom << "]" << std::endl
              << "\tChroma       : " << GetVideoChromaFormatString(pVideoFormat->chromaSubsampling) << std::endl
              << "\tBit depth    : " << pVideoFormat->bit_depth_luma_minus8 + 8 << std::endl;
#endif

    const uint32_t frameBufferSlots = m_videoFrameBuffer ? m_videoFrameBuffer->GetCurrentNumberQueueSlots() : 0;
    uint32_t numDecodeSurfaces = std::max(frameBufferSlots, (pVideoFormat->minNumDecodeSurfaces + m_numDecodeImagesInFlight));
    assert(numDecodeSurfaces <= VulkanVideoFrameBuffer::maxImages);

    int32_t videoQueueFamily = m_vkDevCtx->GetVideoDecodeQueueFamilyIdx();
    VkVideoCodecOperationFlagsKHR videoCodecs = VulkanVideoCapabilities::GetSupportedCodecs(m_vkDevCtx,
            m_vkDevCtx->getPhysicalDevice(),
            &videoQueueFamily,
            VK_QUEUE_VIDEO_DECODE_BIT_KHR,
            VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR
            | VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR
            | VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR
            | VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR
    );
    assert(videoCodecs != VK_VIDEO_CODEC_OPERATION_NONE_KHR);

    if (m_dumpDecodeData) {
        LOG_S_INFO << "\t" << std::hex << videoCodecs << " HW codec types are available: " << std::dec << std::endl;
    }

    VkVideoCodecOperationFlagBitsKHR videoCodec = pVideoFormat->codec;

    if (m_dumpDecodeData) {
        LOG_S_INFO << "\tcodec " << VkVideoCoreProfile::CodecToName(videoCodec) << std::endl;
    }

    // A bit depth Vulkan Video has no flag for (a 9-bit chroma plane) has no profile to ask about.
    if ((pVideoFormat->lumaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_INVALID_KHR) ||
        (pVideoFormat->chromaBitDepth == VK_VIDEO_COMPONENT_BIT_DEPTH_INVALID_KHR)) {
        LOG_S_INFO << "*** The sequence's bit depth has no Vulkan Video profile ***" << std::endl;
        m_videoSequenceResult = VK_ERROR_VIDEO_PROFILE_FORMAT_NOT_SUPPORTED_KHR;
        return -1;
    }

    VkVideoCoreProfile videoProfile(videoCodec, pVideoFormat->chromaSubsampling, pVideoFormat->lumaBitDepth, pVideoFormat->chromaBitDepth,
                                    pVideoFormat->codecProfile, pVideoFormat->canUseFields ?
                                        VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_INTERLACED_INTERLEAVED_LINES_BIT_KHR :
                                        VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR);
    // A sequence with film grain parameters needs a session that applies film grain.
    videoProfile.SetAV1FilmGrainSupport(pVideoFormat->filmGrainUsed ? VK_TRUE : VK_FALSE);
    if (!VulkanVideoCapabilities::IsCodecTypeSupported(m_vkDevCtx,
                                                       m_vkDevCtx->GetVideoDecodeQueueFamilyIdx(),
                                                       videoCodec)) {
        LOG_S_INFO << "*** The video codec " << VkVideoCoreProfile::CodecToName(videoCodec) << " is not supported! ***" << std::endl;
        // A refusal is the device's answer for this stream, not a programming error; the caller
        // reports it through GetVideoSequenceResult(), here and below.
        m_videoSequenceResult = VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR;
        return -1;
    }

    if (m_videoFormat.coded_width && m_videoFormat.coded_height) {
        // A sequence after the first may change the session and the pictures: the decodes in flight
        // finish first.
        if (m_surfaceMode == SurfaceMode::FrameBuffer) {
            // The frame buffer's images are also read by the player's display, on other queues.
            m_vkDevCtx->MultiThreadedQueueWaitIdle(VulkanDeviceContext::DECODE, m_currentVideoQueueIndx);
            if (*m_vkDevCtx) {
                m_vkDevCtx->DeviceWaitIdle();
            }
        } else {
            // A decode context waits for its own decodes only: other contexts and other threads keep
            // submitting to the device and its queues.
            WaitOwnWork();
        }
    }

#if !defined(VK_VIDEO_NO_STDOUT_INFO)
    LOG_S_INFO << "Video Decoding Params:" << std::endl
              << "\tNum Surfaces : " << numDecodeSurfaces << std::endl
              << "\tResize       : " << m_codedExtent.width << " x " << m_codedExtent.height << std::endl;
#endif

    uint32_t maxDpbSlotCount = pVideoFormat->maxNumDpbSlots;

    assert(VK_VIDEO_CHROMA_SUBSAMPLING_MONOCHROME_BIT_KHR == pVideoFormat->chromaSubsampling ||
           VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR == pVideoFormat->chromaSubsampling ||
           VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR == pVideoFormat->chromaSubsampling ||
           VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR == pVideoFormat->chromaSubsampling);


    VkVideoCapabilitiesKHR videoCapabilities;
    VkVideoDecodeCapabilitiesKHR videoDecodeCapabilities;
    VkResult result = VulkanVideoCapabilities::GetVideoDecodeCapabilities(m_vkDevCtx, videoProfile,
                                                                          videoCapabilities,
                                                                          videoDecodeCapabilities);
    if (result != VK_SUCCESS && videoCodec == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
        // The reported H.264 profile may not be supported (e.g., Baseline profile
        // doesn't support interlaced content). Try upgrading to a higher profile.
        // High is a strict superset of Baseline and Main, matching NVCUVID/CUVID behavior.
        static constexpr uint32_t h264ProfileUpgradePath[] = {
            STD_VIDEO_H264_PROFILE_IDC_MAIN,
            STD_VIDEO_H264_PROFILE_IDC_HIGH,
        };
        for (uint32_t upgradedProfile : h264ProfileUpgradePath) {
            LOG_S_WARN << "H.264 profile_idc=" << pVideoFormat->codecProfile
                      << " capabilities query failed (result=" << result
                      << "). Retrying with profile_idc=" << upgradedProfile << std::endl;

            videoProfile = VkVideoCoreProfile(videoCodec,
                                              pVideoFormat->chromaSubsampling,
                                              pVideoFormat->lumaBitDepth,
                                              pVideoFormat->chromaBitDepth,
                                              upgradedProfile,
                                              pVideoFormat->canUseFields ?
                                                  VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_INTERLACED_INTERLEAVED_LINES_BIT_KHR :
                                                  VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR);

            result = VulkanVideoCapabilities::GetVideoDecodeCapabilities(m_vkDevCtx, videoProfile,
                                                                         videoCapabilities,
                                                                         videoDecodeCapabilities);
            if (result == VK_SUCCESS) {
                LOG_S_WARN << "H.264 profile upgraded to profile_idc="
                          << upgradedProfile << " successfully." << std::endl;
                break;
            }
        }
    }
    if (result != VK_SUCCESS && videoCodec == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
        // The reported H.265 profile may be invalid (e.g., FFmpeg reports profile=0
        // for some streams, which maps to an invalid StdVideoH265ProfileIdc).
        // Try Main and Main10 which cover the vast majority of H.265 content.
        static constexpr uint32_t h265ProfileUpgradePath[] = {
            STD_VIDEO_H265_PROFILE_IDC_MAIN,
            STD_VIDEO_H265_PROFILE_IDC_MAIN_10,
        };
        for (uint32_t upgradedProfile : h265ProfileUpgradePath) {
            LOG_S_WARN << "H.265 profile_idc=" << pVideoFormat->codecProfile
                      << " capabilities query failed (result=" << result
                      << "). Retrying with profile_idc=" << upgradedProfile << std::endl;

            videoProfile = VkVideoCoreProfile(videoCodec,
                                              pVideoFormat->chromaSubsampling,
                                              pVideoFormat->lumaBitDepth,
                                              pVideoFormat->chromaBitDepth,
                                              upgradedProfile);

            result = VulkanVideoCapabilities::GetVideoDecodeCapabilities(m_vkDevCtx, videoProfile,
                                                                         videoCapabilities,
                                                                         videoDecodeCapabilities);
            if (result == VK_SUCCESS) {
                LOG_S_WARN << "H.265 profile upgraded to profile_idc="
                          << upgradedProfile << " successfully." << std::endl;
                break;
            }
        }
    }
    if (result != VK_SUCCESS) {
        LOG_S_ERROR << "*** Could not get Video Capabilities :" << result << " ***" << std::endl;
        m_videoSequenceResult = result;
        return -1;
    }
    m_capabilityFlags = videoDecodeCapabilities.flags;
    // --preferDistinctOutput: with both modes reported, drop COINCIDE, so that the formats, the
    // images and every decode take the distinct output.
    if (m_preferDistinctOutput &&
        ((m_capabilityFlags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_DISTINCT_BIT_KHR) != 0)) {
        m_capabilityFlags &= ~VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR;
    }
    LOG_S_INFO << "Decode output: "
               << (((m_capabilityFlags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR) != 0)
                       ? "DPB_AND_OUTPUT_COINCIDE" : "DPB_AND_OUTPUT_DISTINCT")
               << std::endl;
    m_dpbAndOutputCoincide = (m_capabilityFlags & VK_VIDEO_DECODE_CAPABILITY_DPB_AND_OUTPUT_COINCIDE_BIT_KHR);
    VkFormat dpbImageFormat = VK_FORMAT_UNDEFINED;
    VkFormat outImageFormat = VK_FORMAT_UNDEFINED;
    result = VulkanVideoCapabilities::GetSupportedVideoFormats(m_vkDevCtx, videoProfile,
                                                               m_capabilityFlags,
                                                               outImageFormat,
                                                               dpbImageFormat);
    if (result != VK_SUCCESS) {
        LOG_S_ERROR << "*** Could not get supported video formats :" << result << " ***" << std::endl;
        m_videoSequenceResult = result;
        return -1;
    }

    // An AV1 frame's size changes inside its sequence, up to the largest the sequence header states
    // (max_session_width, max_session_height). The pictures are allocated at that size when the
    // device decodes it: a larger session later would reset the decoder and lose its references.
    if ((pVideoFormat->max_session_width <= videoCapabilities.maxCodedExtent.width) &&
        (pVideoFormat->max_session_height <= videoCapabilities.maxCodedExtent.height)) {
        imageExtent.width = std::max(imageExtent.width, pVideoFormat->max_session_width);
        imageExtent.height = std::max(imageExtent.height, pVideoFormat->max_session_height);
    }

    // A picture larger than the device decodes: no session can be created for it
    // (VUID-VkVideoSessionCreateInfoKHR-maxCodedExtent-04851).
    if ((imageExtent.width > videoCapabilities.maxCodedExtent.width) || (imageExtent.height > videoCapabilities.maxCodedExtent.height)) {
        LOG_S_INFO << "*** The coded extent " << imageExtent.width << " x " << imageExtent.height
                  << " is larger than the device decodes (" << videoCapabilities.maxCodedExtent.width << " x "
                  << videoCapabilities.maxCodedExtent.height << ") ***" << std::endl;
        m_videoSequenceResult = VK_ERROR_FORMAT_NOT_SUPPORTED;
        return -1;
    }

    // A picture smaller than the device decodes: every decode codes m_codedExtent, which must be at
    // least minCodedExtent (VUID-vkCmdDecodeVideoKHR-pDecodeInfo-07145). The image extent, at least
    // the coded extent, is then within the session's limits too.
    if ((m_codedExtent.width < videoCapabilities.minCodedExtent.width) || (m_codedExtent.height < videoCapabilities.minCodedExtent.height)) {
        LOG_S_INFO << "*** The coded extent " << m_codedExtent.width << " x " << m_codedExtent.height
                  << " is smaller than the device decodes (" << videoCapabilities.minCodedExtent.width << " x "
                  << videoCapabilities.minCodedExtent.height << ") ***" << std::endl;
        m_videoSequenceResult = VK_ERROR_FORMAT_NOT_SUPPORTED;
        return -1;
    }

    uint32_t alignWidth = videoCapabilities.pictureAccessGranularity.width - 1;
    imageExtent.width = ((imageExtent.width + alignWidth) & ~alignWidth);
    uint32_t alignHeight = videoCapabilities.pictureAccessGranularity.height - 1;
    imageExtent.height = ((imageExtent.height + alignHeight) & ~alignHeight);

    // Whole chroma samples too, which a granularity of 1 does not give at the odd coded extent an
    // AV1 or VP9 picture can have: an image of a 4:2:0 format has an even width and height, one of
    // a 4:2:2 format an even width (VUID-VkImageCreateInfo-format-04712,
    // VUID-VkImageCreateInfo-format-04713). The DPB, output and filter images share this extent.
    const VkMpFormatInfo* dpbFormatInfo = YcbcrVkFormatInfo(dpbImageFormat);
    if ((dpbFormatInfo != nullptr) && dpbFormatInfo->planesLayout.secondaryPlaneSubsampledX) {
        imageExtent.width = vk::alignedSize(imageExtent.width, 2u);
    }
    if ((dpbFormatInfo != nullptr) && dpbFormatInfo->planesLayout.secondaryPlaneSubsampledY) {
        imageExtent.height = vk::alignedSize(imageExtent.height, 2u);
    }

    VkVideoSessionCreateFlagsKHR sessionCreateFlags{};

#ifdef VK_KHR_video_maintenance1
    m_videoMaintenance1FeaturesSupported = VulkanVideoCapabilities::GetVideoMaintenance1FeatureSupported(m_vkDevCtx);
    if (m_videoMaintenance1FeaturesSupported) {
        sessionCreateFlags |= VK_VIDEO_SESSION_CREATE_INLINE_QUERIES_BIT_KHR;
    }
#endif // VK_KHR_video_maintenance1
    // Only a device created with VK_KHR_video_maintenance2, which CreateVulkanDevice() then creates with
    // its videoMaintenance2 feature, takes the flag (VUID-VkVideoSessionCreateInfoKHR-flags-10398).
    if ((m_vkDevCtx->FindRequiredDeviceExtension(VK_KHR_VIDEO_MAINTENANCE_2_EXTENSION_NAME) != nullptr) &&
        VulkanVideoCapabilities::GetVideoMaintenance2FeatureSupported(m_vkDevCtx)) {
        sessionCreateFlags |= VK_VIDEO_SESSION_CREATE_INLINE_SESSION_PARAMETERS_BIT_KHR;
    }

    // The session's size and DPB slots, per codec (a picture references only slots its own session
    // set up, so a session recreated for a larger size loses every reference):
    //  - H.264 and H.265 change size only with a new sequence parameter set, activated at a picture
    //    that empties the DPB. The session takes the stream's size, rounded up to whole macroblocks
    //    (H.264) or largest coding tree blocks (H.265), so a new SPS recreates it only for a larger
    //    size, when nothing older is referenced anyway. An H.264 session takes the SPS's
    //    max_num_ref_frames and the current picture as its DPB slots, which a new SPS changes at the
    //    same IDR; an H.265 session the codec's most, as its memory does not depend on the count.
    //  - VP9 and AV1 change size at any frame and keep referencing pictures of the old size. The
    //    session takes the larger of the stream's size and 4096x2304 in each dimension, at most the
    //    device's largest for the profile, and the codec's 8 references and the current picture: a
    //    frame-size change within that keeps it. A larger frame recreates it; a picture that then
    //    references a picture of the session before is refused (m_staleReferences), and a key frame
    //    starts cleanly.
    const SessionSize sessionSize = GetSessionSize(videoCodec, imageExtent, pVideoFormat->maxNumDpbSlots, videoCapabilities);
    // The profile's largest where the driver's H.265 session memory is too small for some streams of the
    // session's size (VulkanVideoDriverQuirks::h265DecodeSessionAtMaxCodedExtent).
    const bool sessionAtMaxCodedExtent = m_driverQuirks.h265DecodeSessionAtMaxCodedExtent &&
                                         (videoCodec == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR);
    const VkExtent2D sessionMaxCodedExtent = sessionAtMaxCodedExtent ? videoCapabilities.maxCodedExtent : sessionSize.maxCodedExtent;
    const uint32_t sessionMaxDpbSlots = sessionSize.maxDpbSlots;
    // The active reference pictures: one per DPB slot, up to 16 references. A session that decodes
    // fields takes every one the device allows, as a reference to both fields of a frame counts twice
    // (VUID-vkCmdDecodeVideoKHR-activeReferencePictureCount-07150). The compatibility check asks for
    // the counts the session is created with, so an unchanged sequence keeps its session.
    uint32_t sessionMaxActiveReferencePictures = pVideoFormat->canUseFields ?
            videoCapabilities.maxActiveReferencePictures :
            std::min<uint32_t>(sessionMaxDpbSlots, vk::video::dec::MaxReferenceSlots);
    sessionMaxActiveReferencePictures = std::min(sessionMaxActiveReferencePictures, videoCapabilities.maxActiveReferencePictures);

    bool sessionRecreated = false;
    if (!m_videoSession ||
            !m_videoSession->IsCompatible( m_vkDevCtx,
                                           sessionCreateFlags,
                                           m_vkDevCtx->GetVideoDecodeQueueFamilyIdx(),
                                           &videoProfile,
                                           outImageFormat,
                                           sessionMaxCodedExtent,
                                           dpbImageFormat,
                                           sessionMaxDpbSlots,
                                           sessionMaxActiveReferencePictures) ) {

        result = VulkanVideoSession::Create( m_vkDevCtx,
                                             sessionCreateFlags,
                                             m_vkDevCtx->GetVideoDecodeQueueFamilyIdx(),
                                             &videoProfile,
                                             outImageFormat,
                                             sessionMaxCodedExtent,
                                             dpbImageFormat,
                                             sessionMaxDpbSlots,
                                             sessionMaxActiveReferencePictures,
                                             nullptr,
                                             m_videoSession);

        // after creating a new video session, we need codec reset.
        m_resetDecoder = VK_TRUE;
        sessionRecreated = true;
        if (result != VK_SUCCESS) {
            LOG_S_ERROR << "*** Could not create the video session: " << result << " ***" << std::endl;
            m_videoSequenceResult = result;
            return -1;
        }

        // The parameters objects made so far were created for the previous session, which a picture
        // of this one cannot begin coding with (VUID-VkVideoBeginCodingInfoKHR-videoSessionParameters-04857).
        // The pictures that follow take a new object, made for this session from the latest set of
        // each key.
        if (m_currentPictureParameters && !m_currentPictureParameters->IsForSession(m_videoSession)) {
            VkSharedBaseObj<VkParserVideoPictureParameters> noTemplate;
            VkSharedBaseObj<VkParserVideoPictureParameters> sessionPictureParameters;
            result = VkParserVideoPictureParameters::Create(m_vkDevCtx, noTemplate, sessionPictureParameters);
            if (result != VK_SUCCESS) {
                m_videoSequenceResult = result;
                return -1;
            }
            // The map orders the keys by type: VPS, then SPS, then PPS.
            for (auto& entry : m_pictureParametersSets) {
                sessionPictureParameters->AddPictureParametersToQueue(entry.second);
            }
            m_currentPictureParameters = sessionPictureParameters;
            TrackPictureParameters(m_currentPictureParameters);
        }
    }

    if (m_surfaceMode == SurfaceMode::Imported) {
#ifdef __linux__
        // A video image with a DRM format modifier must be one of the formats the device lists for
        // the profile (VUID-VkImageCreateInfo-pNext-06811). Where none is listed with modifier
        // tiling, the surfaces go through an OPAQUE_FD in optimal tiling instead. The list is the one
        // for the surfaces' own usage, as the image is created with (the spec queries with the full
        // usage): a device without coincide output lists nothing for decode output and DPB together.
        m_surfaceImportOpaque = !m_surfaceImportDmaBuf;
        VkPhysicalDeviceVideoFormatInfoKHR videoFormatInfo = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR};
        videoFormatInfo.pNext = videoProfile.GetProfileListInfo();
        videoFormatInfo.imageUsage = m_decodeDevice->GetSurfaceUsage(dpbImageFormat, videoProfile.GetProfileListInfo());
        uint32_t videoFormatCount = 0;
        m_vkDevCtx->GetPhysicalDeviceVideoFormatPropertiesKHR(m_vkDevCtx->getPhysicalDevice(), &videoFormatInfo, &videoFormatCount, nullptr);
        std::vector<VkVideoFormatPropertiesKHR> videoFormats(videoFormatCount, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
        m_vkDevCtx->GetPhysicalDeviceVideoFormatPropertiesKHR(m_vkDevCtx->getPhysicalDevice(), &videoFormatInfo, &videoFormatCount,
                                                              videoFormats.data());
        for (uint32_t i = 0; i < videoFormatCount; i++) {
            if ((videoFormats[i].format == dpbImageFormat) && (videoFormats[i].imageTiling == VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT)) {
                m_surfaceImportOpaque = false;
            }
        }
        // The modifier the exported surfaces take: one the format offers for decode output and
        // transfer, the smallest block height first.
        VkDrmFormatModifierUtils drmUtils(m_vkDevCtx);
        m_surfaceDrmModifier = drmUtils.SelectModifier(dpbImageFormat, VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT,
                                                       -1, VkDrmFormatModifierUtils::BlockHeightPref::PreferSmallest,
                                                       VkDrmFormatModifierUtils::CompressionPref::PreferUncompressed,
                                                       /*allowLinear=*/false);
        if (m_surfaceImportOpaque) {
            LOG_S_INFO << "Imported surfaces: OPAQUE_FD in optimal tiling (no video format with modifier tiling)" << std::endl;
        } else {
            LOG_S_INFO << "Imported surfaces: DRM format modifier 0x" << std::hex << m_surfaceDrmModifier << std::dec << std::endl;
        }
#endif
    }
    if (m_surfaceMode != SurfaceMode::FrameBuffer) {
        m_surfaceFormat = dpbImageFormat;
        m_surfaceProfile = videoProfile;
        m_surfaceMaxExtent = {imageExtent.width, imageExtent.height};
        m_pictureAccessGranularity = videoCapabilities.pictureAccessGranularity;
        // A device without separate reference images keeps its DPB in one image (VUID-VkVideoBeginCodingInfoKHR-flags-07244),
        // and a device without coincide output writes the output to another image than the setup picture.
        m_contextDpb = m_forceContextDpb || ((videoCapabilities.flags & VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR) == 0) ||
                       (m_dpbAndOutputCoincide == VK_FALSE);
        if (m_contextDpb) {
            result = CreateContextDpb(videoProfile, dpbImageFormat, imageExtent, sessionMaxDpbSlots);
            if (result != VK_SUCCESS) {
                LOG_S_ERROR << "*** Could not create the context DPB: " << result << " ***" << std::endl;
                m_videoSequenceResult = result;
                return -1;
            }
            if (m_resetDecoder) {
                m_contextDpbLayouts.assign(m_contextDpbLayouts.size(), VK_IMAGE_LAYOUT_UNDEFINED);
            }
        }
        if (m_jobSurfaces.size() < numDecodeSurfaces) {
            m_jobSurfaces.resize(numDecodeSurfaces);
        }
        LOG_S_INFO << "Decode surfaces: "
                   << ((m_surfaceMode == SurfaceMode::Implicit)   ? "implicit"
                       : (m_surfaceMode == SurfaceMode::Explicit) ? "explicit"
                       : (m_surfaceMode == SurfaceMode::Imported) ? "imported"
                                                                  : "context")
                   << (m_contextDpb ? ", context DPB" : "") << std::endl;
    }

    uint8_t imageSpecsIndex = 0;
    m_imageSpecsIndex.decodeDpb = imageSpecsIndex++;
    std::array<VulkanVideoFrameBuffer::ImageSpec, DecodeFrameBufferIf::MAX_PER_FRAME_IMAGE_TYPES> imageSpecs;
    imageSpecs[m_imageSpecsIndex.decodeDpb].imageTypeIdx = m_imageSpecsIndex.decodeDpb;
    imageSpecs[m_imageSpecsIndex.decodeDpb].imageTypeMask |= DecodeFrameBufferIf::IMAGE_TYPE_MASK_DECODE_DPB;

    assert((videoCodec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) || !pVideoFormat->filmGrainUsed);
    bool filmGrainEnabled = ((videoCodec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) && pVideoFormat->filmGrainUsed);

    if ((m_dpbAndOutputCoincide == VK_FALSE) || filmGrainEnabled) {
        // The implementation does not support dpbAndOutputCoincide or can support filmGrain output
        m_useSeparateOutputImages = VK_TRUE;

        // At least two (2) image types : one for DPB and another for the output and/or AV1 FilmGrain
        m_imageSpecsIndex.decodeOut = imageSpecsIndex++;
        imageSpecs[m_imageSpecsIndex.decodeOut].imageTypeIdx = m_imageSpecsIndex.decodeOut;
        imageSpecs[m_imageSpecsIndex.decodeOut].imageTypeMask |= DecodeFrameBufferIf::IMAGE_TYPE_MASK_DECODE_OUT;

        if (filmGrainEnabled) {
            m_imageSpecsIndex.filmGrainOut  = m_imageSpecsIndex.decodeOut;
            imageSpecs[m_imageSpecsIndex.decodeOut].imageTypeMask |= DecodeFrameBufferIf::IMAGE_TYPE_MASK_FILM_GRAIN_OUT;
            m_numImageTypesEnabled |= DecodeFrameBufferIf::IMAGE_TYPE_MASK_FILM_GRAIN_OUT;
        }

    } else {

        // outImageSpecsIndex = 0; // decode_dpb == decode_out
        imageSpecs[m_imageSpecsIndex.decodeDpb].imageTypeMask |= DecodeFrameBufferIf::IMAGE_TYPE_MASK_DECODE_OUT;

    }
    m_numImageTypesEnabled |= DecodeFrameBufferIf::IMAGE_TYPE_MASK_DECODE_OUT;

    if(!(videoCapabilities.flags & VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR)) {
        // The implementation does not support individual images for DPB and so must use arrays
        m_useImageArray = VK_TRUE;
        m_useImageViewArray = VK_FALSE;
    }

    // The linear picture written to a file. In distinct mode the decoder writes a linear output
    // image directly when the device reports VK_IMAGE_TILING_LINEAR for decode output images of the
    // output format. Otherwise a decode family with transfer copies the output to a linear image;
    // a decode family without transfer has the compute filter's YCBCRCOPY write it, when there is a
    // compute queue and the output format query, asked with the usage the filter adds to the decode
    // images, lists the format; else, and in a surface mode, the copy runs on the decode copy family.
    bool linearDecodeOutput = false;
    if ((m_enableDecodeComputeFilter == VK_FALSE) && (m_useLinearOutput == VK_TRUE)) {
        if (m_dpbAndOutputCoincide == VK_FALSE) {
            VkFormat outFormats[16];
            VkImageTiling outTilings[16];
            uint32_t outFormatCount = 16;
            if (VulkanVideoCapabilities::GetVideoFormats(m_vkDevCtx, videoProfile, VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR,
                                                         outFormatCount, outFormats, outTilings) == VK_SUCCESS) {
                for (uint32_t i = 0; i < outFormatCount; i++) {
                    linearDecodeOutput = linearDecodeOutput ||
                                         ((outFormats[i] == outImageFormat) && (outTilings[i] == VK_IMAGE_TILING_LINEAR));
                }
            }
        }

        const bool haveComputeQueue = (m_vkDevCtx->GetComputeQueueFamilyIdx() >= 0) &&
                                      (m_vkDevCtx->GetComputeQueue() != VK_NULL_HANDLE);
        bool filterUsageListed = false;
        if (!linearDecodeOutput && haveComputeQueue &&
            ((m_vkDevCtx->GetVideoDecodeQueueFlag() & VK_QUEUE_TRANSFER_BIT) == 0)) {
            const VkImageUsageFlags filterReadUsage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
            const VkImageUsageFlags outputUsage = (m_dpbAndOutputCoincide == VK_TRUE) ?
                (VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | filterReadUsage) :
                (VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | filterReadUsage);
            const VkFormat filterInputFormat = (m_dpbAndOutputCoincide == VK_TRUE) ? dpbImageFormat : outImageFormat;
            VkFormat listedFormats[16];
            uint32_t listedFormatCount = 16;
            if (VulkanVideoCapabilities::GetVideoFormats(m_vkDevCtx, videoProfile, outputUsage,
                                                         listedFormatCount, listedFormats) == VK_SUCCESS) {
                for (uint32_t i = 0; i < listedFormatCount; i++) {
                    filterUsageListed = filterUsageListed || (listedFormats[i] == filterInputFormat);
                }
            }
        }

        // The filter's output image, as the frame buffer creates it below: the output format, LINEAR,
        // STORAGE and SAMPLED through per-plane views (MUTABLE_FORMAT, EXTENDED_USAGE).
        bool linearFilterOutputSupported = false;
        if (filterUsageListed) {
            VkPhysicalDeviceImageFormatInfo2 linearOutInfo{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2};
            linearOutInfo.format = outImageFormat;
            linearOutInfo.type = VK_IMAGE_TYPE_2D;
            linearOutInfo.tiling = VK_IMAGE_TILING_LINEAR;
            linearOutInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            linearOutInfo.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
            VkImageFormatProperties2 linearOutProperties{VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2};
            linearFilterOutputSupported =
                (m_vkDevCtx->GetPhysicalDeviceImageFormatProperties2(m_vkDevCtx->getPhysicalDevice(), &linearOutInfo,
                                                                     &linearOutProperties) == VK_SUCCESS);
        }

        if (VkVideoDecoderChooseLinearOutputPath(false, linearDecodeOutput, m_vkDevCtx->GetVideoDecodeQueueFlag(), haveComputeQueue,
                                                 filterUsageListed, linearFilterOutputSupported,
                                                 m_surfaceMode != SurfaceMode::FrameBuffer) ==
            VkVideoDecoderLinearOutputPath::ComputeFilter) {
            m_enableDecodeComputeFilter = VK_TRUE;
            m_filterType = VulkanFilterYuvCompute::YCBCRCOPY;
        }
    }

    if (m_enableDecodeComputeFilter) {

        const VkSamplerYcbcrRange ycbcrRange = VkVideoCoreProfile::CodecFullRangeToYCbCrRange(
                pVideoFormat->video_signal_description.video_full_range_flag);
        const VkSamplerYcbcrModelConversion ycbcrModelConversion = VkVideoCoreProfile::CodecColorPrimariesToYCbCrModel(
                pVideoFormat->video_signal_description.color_primaries);
        const YcbcrPrimariesConstants ycbcrPrimariesConstants = VkVideoCoreProfile::CodecGetMatrixCoefficients(
                pVideoFormat->video_signal_description.matrix_coefficients);

        const VkFormat inputFormat = dpbImageFormat;
        const VkFormat outputFormat = outImageFormat;

        const VkSamplerYcbcrConversionCreateInfo ycbcrConversionCreateInfo {
                   VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO,
                   nullptr,
                   inputFormat,
                   ycbcrModelConversion,
                   ycbcrRange,
                   { VK_COMPONENT_SWIZZLE_IDENTITY,
                     VK_COMPONENT_SWIZZLE_IDENTITY,
                     VK_COMPONENT_SWIZZLE_IDENTITY,
                     VK_COMPONENT_SWIZZLE_IDENTITY
                   },
                   VK_CHROMA_LOCATION_MIDPOINT,
                   VK_CHROMA_LOCATION_MIDPOINT,
                   VK_FILTER_LINEAR,
                   false
                   };

        static const VkSamplerCreateInfo samplerInfo = {
                   VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                   nullptr,
                   0,
                   VK_FILTER_LINEAR, VK_FILTER_LINEAR, VK_SAMPLER_MIPMAP_MODE_NEAREST,
                   VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                   // mipLodBias  anisotropyEnable  maxAnisotropy  compareEnable      compareOp         minLod  maxLod          borderColor
                   // unnormalizedCoordinates
                   0.0, false, 0.00, false, VK_COMPARE_OP_NEVER, 0.0, 16.0, VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE, false
        };

        uint32_t filterFlags = VulkanFilterYuvCompute::FLAG_NONE;

        result = VulkanFilterYuvCompute::Create(m_vkDevCtx,
                                                m_vkDevCtx->GetComputeQueueFamilyIdx(),
                                                0,
                                                m_filterType,
                                                numDecodeSurfaces + 1,
                                                inputFormat,
                                                outputFormat,
                                                filterFlags,
                                                &ycbcrConversionCreateInfo,
                                                &ycbcrPrimariesConstants,
                                                &samplerInfo,
                                                m_yuvFilter);
        if (result == VK_SUCCESS) {

            // We need extra image for the filter output - linear or optimal image
            m_imageSpecsIndex.filterOut = imageSpecsIndex++;
            imageSpecs[m_imageSpecsIndex.filterOut].imageTypeIdx = m_imageSpecsIndex.filterOut;
            imageSpecs[m_imageSpecsIndex.filterOut].imageTypeMask |= DecodeFrameBufferIf::IMAGE_TYPE_MASK_FILTER_OUT;
            m_numImageTypesEnabled |= DecodeFrameBufferIf::IMAGE_TYPE_MASK_FILTER_OUT;

            if (m_useLinearOutput == VK_TRUE) {
                // TODO: Check if the compute operation supports an output against linear images.
                // At this point the assumption is that if the compute filter is enabled
                // it also supports linear image output, which may be wrong.
                imageSpecs[m_imageSpecsIndex.filterOut].imageTypeMask |= DecodeFrameBufferIf::IMAGE_TYPE_MASK_LINEAR_OUT;
                m_numImageTypesEnabled |= DecodeFrameBufferIf::IMAGE_TYPE_MASK_LINEAR_OUT;

                // When we use the compute filter, the assumption is that it can output directly
                // to a linear layout. Set the linearOut to the same index of the filterOut.
                m_imageSpecsIndex.linearOut = m_imageSpecsIndex.filterOut;
            }

        } else {

            m_enableDecodeComputeFilter = VK_FALSE;
        }

    }

    if ((m_enableDecodeComputeFilter == VK_FALSE) && (m_useLinearOutput == VK_TRUE)) {

        // If the compute filter is not enabled and we need linear images: the decode output
        // itself (linearDecodeOutput, above), or a transfer copy.
        if (!linearDecodeOutput) {
            // Use a transfer operation to copy the decoder's output to a linear image.
            m_useTransferOperation = VK_TRUE;

            // We need an extra image for the transfer output - linear or optimal image
            m_imageSpecsIndex.linearOut = imageSpecsIndex++;
            imageSpecs[m_imageSpecsIndex.linearOut].imageTypeIdx = m_imageSpecsIndex.linearOut;
            imageSpecs[m_imageSpecsIndex.linearOut].imageTypeMask |= DecodeFrameBufferIf::IMAGE_TYPE_MASK_LINEAR_OUT;

        } else {

            imageSpecs[m_imageSpecsIndex.decodeOut].imageTypeMask |= DecodeFrameBufferIf::IMAGE_TYPE_MASK_LINEAR_OUT;

        }

        m_numImageTypesEnabled |= DecodeFrameBufferIf::IMAGE_TYPE_MASK_LINEAR_OUT;
    }

    m_numImageTypes = imageSpecsIndex;

    VkImageUsageFlags outImageUsage = VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR;
    VkImageUsageFlags dpbImageUsage = VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR;

    VkImageUsageFlags extraImageUsage = 0;
    if (m_enableDecodeComputeFilter == VK_TRUE) {

        // If we need to read with a compute shader from the decoder's output
        extraImageUsage |= (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT);;

    } else if (m_useTransferOperation == VK_TRUE) {
        // If we need to transfer from the decoder's output
        extraImageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }

    if (m_enableGraphicsSampleFromDecodeOutput == VK_TRUE) {
        // If we need to read with a fragment shader from the decoder's output
        extraImageUsage |= VK_IMAGE_USAGE_SAMPLED_BIT;
    }

    if (m_enableExternalConsumerExport == VK_TRUE) {
        // External consumers (presenters, encoders) need SAMPLED_BIT for rendering
        // and TRANSFER_SRC_BIT for DMA-BUF export
        extraImageUsage |= VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    }

    if (m_surfaceMode != SurfaceMode::FrameBuffer) {
        // Each picture is copied from its surface into the frame buffer's image for the display path.
        extraImageUsage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    }

    // Select DRM modifier for external consumer export (used below when setting image specs)
    uint64_t exportDrmModifier = 0;
    VkExternalMemoryHandleTypeFlags exportHandleTypes = 0;
    if (m_enableExternalConsumerExport == VK_TRUE) {
#ifdef __linux__
        exportHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;

        VkDrmFormatModifierUtils drmUtils(m_vkDevCtx);
        const VkFormatFeatureFlags required =
            VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;

        drmUtils.DumpAvailableModifiers(outImageFormat, required);

        const auto blockPref = m_enableExportSmallestBlockHeight
            ? VkDrmFormatModifierUtils::BlockHeightPref::PreferSmallest
            : VkDrmFormatModifierUtils::BlockHeightPref::PreferLargest;
        const auto compPref = m_enableExportPreferCompressed
            ? VkDrmFormatModifierUtils::CompressionPref::PreferCompressed
            : VkDrmFormatModifierUtils::CompressionPref::PreferUncompressed;

        exportDrmModifier = drmUtils.SelectModifier(
            outImageFormat, required, m_exportDrmModifierIndex,
            blockPref, compPref, /*allowLinear=*/true);

        // Intel ANV: video decode + DMA_BUF export is unsupported in the
        // experimental Vulkan Video implementation. vkCreateImage fails with
        // VK_ERROR_FEATURE_NOT_PRESENT for any modifier (including LINEAR)
        // combined with VIDEO_DECODE_DST + DMA_BUF export. Fall back to opaque
        // FD export which doesn't require DRM modifiers.
        VkPhysicalDeviceProperties devProps{};
        m_vkDevCtx->GetPhysicalDeviceProperties(m_vkDevCtx->getPhysicalDevice(), &devProps);
        if (devProps.vendorID == 0x8086) {
            LOG_S_INFO << "[VkVideoDecoder] Intel GPU detected — using opaque FD export "
                      << "(ANV video decode doesn't support DMA_BUF export)"
                      << std::endl;
            exportDrmModifier = UINT64_MAX;
            exportHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        }

        if (exportDrmModifier != 0) {
            LOG_S_INFO << "[VkVideoDecoder] Export DRM modifier: 0x" << std::hex
                      << exportDrmModifier << std::dec
                      << " compression=" << VkDrmFormatModifierUtils::GetNvCompression(exportDrmModifier)
                      << " blockHeight=" << (1 << VkDrmFormatModifierUtils::GetNvBlockHeightLog2(exportDrmModifier)) << " GOBs"
                      << (m_exportDrmModifierIndex >= 0 ? " (explicit)" : " (auto)")
                      << std::endl;
        }
#elif defined(_WIN32)
        exportHandleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_WIN32_BIT;
        exportDrmModifier = UINT64_MAX;
        LOG_S_INFO << "[VkVideoDecoder] Win32 opaque handle export enabled for external consumers" << std::endl;
#else
        LOG_ERROR("[VkVideoDecoder] External consumer export requires Linux or Windows\n");
#endif
    }

    if (m_dpbAndOutputCoincide == VK_TRUE) {

        if (!filmGrainEnabled) {
            // AV1 filmGrain uses the output of the decoder, even when in coincide mode
            // Otherwise the output is the same as the setup DPB image
            outImageUsage &= ~VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR;
        }

        // The output in coincide mode is the same as the DPB setup image
        // I.e. the image is used for both, setup DPB and output
        dpbImageUsage |= VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR;

        // Apply the extra usage flags for the decoder's DPB
        dpbImageUsage |= extraImageUsage;

        if (filmGrainEnabled) {
            // For filmGrain, we do also need the decoder's output,
            // because we could be switching between the DPB and the output
            // for each frame.
            outImageUsage |= extraImageUsage;
        }

    } else { // Distinct mode

        // For distinct mode, usually there is no access allowed to the DPB images
        outImageUsage |= extraImageUsage;

    }

    // Image create info for the DPBs
    VulkanVideoFrameBuffer::ImageSpec& imageSpecDpb = imageSpecs[m_imageSpecsIndex.decodeDpb];
    imageSpecDpb.createInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageSpecDpb.createInfo.pNext = nullptr; // the profile will get set in the FB
    imageSpecDpb.createInfo.format = dpbImageFormat;
    imageSpecDpb.createInfo.extent = imageExtent;
    imageSpecDpb.createInfo.arrayLayers = m_useImageArray ? numDecodeSurfaces : 1;
    imageSpecDpb.createInfo.imageType = VK_IMAGE_TYPE_2D;
    imageSpecDpb.createInfo.mipLevels = 1;
    // VVS_DEBUG_PICTURE_MIP_LEVEL=<k>, for implementation tests of mipmapped video pictures: the decoded
    // pictures are level k of images whose level 0 is 2^k times the picture image's extent.
    // VVS_DEBUG_PICTURE_MIP_TIGHT=1 adds 2^(k+1) - 2 to each even dimension of level 0: the largest
    // level 0 whose level k under the VK_NV_ycbcr_image_mipmaps rule (halve, align down to 2, at
    // least 2) is still the picture image's extent, where rounding each level up would give 2 more.
    if (const char* pictureMipLevel = getenv("VVS_DEBUG_PICTURE_MIP_LEVEL")) {
        const uint32_t level = (uint32_t)atoi(pictureMipLevel);
        const bool tight = (level != 0) && (getenv("VVS_DEBUG_PICTURE_MIP_TIGHT") != nullptr);
        const uint32_t pad = tight ? ((2u << level) - 2u) : 0u;
        imageSpecDpb.createInfo.mipLevels = level + 1;
        imageSpecDpb.createInfo.extent.width  = (imageExtent.width  << level) + (((imageExtent.width  & 1u) == 0) ? pad : 0u);
        imageSpecDpb.createInfo.extent.height = (imageExtent.height << level) + (((imageExtent.height & 1u) == 0) ? pad : 0u);
        std::cout << "[VVS_DEBUG_PICTURE_MIP_LEVEL] decoded pictures (" << imageExtent.width << " x " << imageExtent.height
                  << ") at level " << level << " of "
                  << imageSpecDpb.createInfo.extent.width << " x " << imageSpecDpb.createInfo.extent.height
                  << " images" << (tight ? " (tight)" : "") << std::endl;
    }
    imageSpecDpb.createInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageSpecDpb.createInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageSpecDpb.createInfo.usage = dpbImageUsage;
    imageSpecDpb.createInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageSpecDpb.createInfo.queueFamilyIndexCount = 1;
    imageSpecDpb.createInfo.pQueueFamilyIndices = nullptr; // the profile will get set in the FB
    imageSpecDpb.createInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    // The compute filter reads a decoded picture, and writes its own output, through per-plane
    // storage views (R8, R8G8, R16, ...). A view in another format than the image's needs the image
    // created MUTABLE_FORMAT (VUID-VkImageViewCreateInfo-image-01762), and VkImageResourceView
    // creates per-plane views only then; STORAGE usage on a multi-planar format, which has no storage
    // feature of its own, needs EXTENDED_USAGE, the plane formats having it. The video formats list
    // both among their imageCreateFlags.
    const VkImageCreateFlags storagePlaneViewFlags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;
    imageSpecDpb.createInfo.flags = ((dpbImageUsage & VK_IMAGE_USAGE_STORAGE_BIT) != 0) ? storagePlaneViewFlags : 0;
    imageSpecDpb.usesImageArray = m_useImageArray;
    imageSpecDpb.usesImageViewArray = m_useImageViewArray;

    imageSpecDpb.memoryProperty = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
    // External consumer export: set on DPB in coincide mode (DPB IS the output)
    if (m_enableExternalConsumerExport == VK_TRUE && m_dpbAndOutputCoincide == VK_TRUE) {
        imageSpecDpb.exportHandleTypes = exportHandleTypes;
        imageSpecDpb.exportDrmModifier = exportDrmModifier;
    }
    assert(imageSpecDpb.imageTypeIdx == m_imageSpecsIndex.decodeDpb);

    if ((m_imageSpecsIndex.decodeOut != InvalidImageTypeIdx) && (m_imageSpecsIndex.decodeOut != m_imageSpecsIndex.decodeDpb)) {
        // Specify the separate from the DPB output image
        VulkanVideoFrameBuffer::ImageSpec& imageSpecOut = imageSpecs[m_imageSpecsIndex.decodeOut];
        imageSpecOut.createInfo = imageSpecDpb.createInfo;
        imageSpecOut.createInfo.format = outImageFormat;
        imageSpecOut.createInfo.mipLevels = 1;
        imageSpecOut.createInfo.extent = imageExtent;
        imageSpecOut.createInfo.arrayLayers = 1;
        // Linear only when the device reports linear decode output for the profile (see the
        // linear output setup above, film-grain profiles included); otherwise a transfer copies
        // the output to a linear image.
        const bool linearOut = m_useLinearOutput && (m_useTransferOperation == VK_FALSE);
        if (filmGrainEnabled && !linearOut) {
            // Film grain output: use OPTIMAL tiling (CreateExportable will override
            // to DRM modifier if export is enabled via imageSpecOut.exportHandleTypes)
            imageSpecOut.createInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        } else {
            imageSpecOut.createInfo.tiling = linearOut ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL;
            imageSpecOut.memoryProperty    = linearOut ? (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT    |
                                                                    VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                                                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT)  :
                                                                  VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        }

        imageSpecOut.createInfo.usage = outImageUsage;
        imageSpecOut.createInfo.flags = ((outImageUsage & VK_IMAGE_USAGE_STORAGE_BIT) != 0) ? storagePlaneViewFlags : 0;
        // External consumer export: set on output image (distinct mode + film grain)
        if (m_enableExternalConsumerExport == VK_TRUE) {
            imageSpecOut.exportHandleTypes = exportHandleTypes;
            imageSpecOut.exportDrmModifier = exportDrmModifier;
        }
        if (m_useSeparateOutputImages == VK_TRUE) {
            // Add one more image for the separate output image used for platforms
            // requiring a separate output image or the output needs to be linear

            // We will use discrete images for the output, for now.
            // TODO: AV1 needs an output array that matches the DPB array when film grain is enabled.
            // imageSpecs.usesImageArray = m_useImageArray;
            // imageSpecs.usesImageViewArray = m_useImageViewArray;

            if ((outImageUsage & VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR) == 0) {
                // A simple output image not directly used by the decoder
                imageSpecOut.createInfo.pNext = nullptr;
            }
        }
        assert(imageSpecOut.imageTypeIdx == m_imageSpecsIndex.decodeOut);
    }

    uint8_t filterOutImageSpecsIndex = (m_imageSpecsIndex.filterOut != InvalidImageTypeIdx) ?
                                        m_imageSpecsIndex.filterOut : m_imageSpecsIndex.linearOut;

    if (filterOutImageSpecsIndex != InvalidImageTypeIdx) {
        VulkanVideoFrameBuffer::ImageSpec& imageSpecFilter = imageSpecs[filterOutImageSpecsIndex];
        imageSpecFilter.createInfo = imageSpecDpb.createInfo;
        imageSpecFilter.createInfo.format = outImageFormat;
        imageSpecFilter.createInfo.mipLevels = 1;
        imageSpecFilter.createInfo.extent = imageExtent;
        imageSpecFilter.createInfo.arrayLayers = 1;

        if (m_enableDecodeComputeFilter == VK_TRUE) {

            // This is the image for the compute filter output: VK_IMAGE_USAGE_STORAGE_BIT
            imageSpecFilter.createInfo.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
            imageSpecFilter.createInfo.flags = storagePlaneViewFlags;

        } else if (m_useTransferOperation == VK_TRUE) {

            // This is the image for the transfer output operation to linear : VK_IMAGE_USAGE_TRANSFER_DST_BIT
            imageSpecFilter.createInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;

        } else {
            assert(!"Invalid filter usage - you must use the compute or transfer filter");
        }

        if (m_enableGraphicsSampleFromDecodeOutput == VK_TRUE) {
            // This image can be also used as a sampled texture for the display presentation : VK_IMAGE_USAGE_SAMPLED_BIT
            imageSpecFilter.createInfo.usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
        }

        imageSpecFilter.createInfo.tiling = (m_useLinearOutput == VK_TRUE) ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL;
        imageSpecFilter.memoryProperty    = (m_useLinearOutput == VK_TRUE) ? ( VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT    |
                                                                                   VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                                                                   VK_MEMORY_PROPERTY_HOST_CACHED_BIT)  :
                                                                               VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;

        assert(imageSpecFilter.imageTypeIdx == filterOutImageSpecsIndex);

        // Create a YCbCr conversion for the filter output so the image view gets
        // both a combined sampled view (for display) and per-plane storage views
        // (for the compute shader). Without this, only a combined view is created
        // and per-plane writes corrupt the CbCr channel.
        if (m_enableDecodeComputeFilter == VK_TRUE) {
            const VkMpFormatInfo* filterMpInfo = YcbcrVkFormatInfo(outImageFormat);
            if (filterMpInfo != nullptr && (imageSpecFilter.createInfo.usage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
                if (m_filterOutYcbcrConversion != VK_NULL_HANDLE) {
                    m_vkDevCtx->DestroySamplerYcbcrConversion(*m_vkDevCtx, m_filterOutYcbcrConversion, nullptr);
                    m_filterOutYcbcrConversion = VK_NULL_HANDLE;
                }
                VkSamplerYcbcrConversionCreateInfo convCreateInfo{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO};
                convCreateInfo.format = outImageFormat;
                convCreateInfo.ycbcrModel = VkVideoCoreProfile::CodecColorPrimariesToYCbCrModel(
                    pVideoFormat->video_signal_description.color_primaries);
                convCreateInfo.ycbcrRange = VkVideoCoreProfile::CodecFullRangeToYCbCrRange(
                    pVideoFormat->video_signal_description.video_full_range_flag);
                convCreateInfo.components = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                              VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
                convCreateInfo.xChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
                convCreateInfo.yChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
                convCreateInfo.chromaFilter = VK_FILTER_LINEAR;
                convCreateInfo.forceExplicitReconstruction = VK_FALSE;

                VkResult convResult = m_vkDevCtx->CreateSamplerYcbcrConversion(
                    *m_vkDevCtx, &convCreateInfo, nullptr, &m_filterOutYcbcrConversion);
                if (convResult == VK_SUCCESS) {
                    imageSpecFilter.ycbcrConversion = m_filterOutYcbcrConversion;
                }

                // EXTENDED_USAGE_BIT allows per-plane views with storage usage even though
                // the base multi-planar format may not support VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT.
                imageSpecFilter.createInfo.flags |= VK_IMAGE_CREATE_EXTENDED_USAGE_BIT |
                                                     VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
            }
        }
    }

    assert(imageSpecsIndex < DecodeFrameBufferIf::MAX_PER_FRAME_IMAGE_TYPES);

    // Create a YCbCr conversion for multi-planar DPB images so the combined view can
    // be created with VkSamplerYcbcrConversionInfo (required by VUID-06415 for SAMPLED_BIT).
    if (m_dpbYcbcrConversion != VK_NULL_HANDLE) {
        m_vkDevCtx->DestroySamplerYcbcrConversion(*m_vkDevCtx, m_dpbYcbcrConversion, nullptr);
        m_dpbYcbcrConversion = VK_NULL_HANDLE;
    }
    const VkMpFormatInfo* dpbMpInfo = YcbcrVkFormatInfo(dpbImageFormat);
    if (dpbMpInfo != nullptr && (dpbImageUsage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
        VkSamplerYcbcrConversionCreateInfo convCreateInfo{VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO};
        convCreateInfo.format = dpbImageFormat;
        convCreateInfo.ycbcrModel = VkVideoCoreProfile::CodecColorPrimariesToYCbCrModel(
            pVideoFormat->video_signal_description.color_primaries);
        convCreateInfo.ycbcrRange = VkVideoCoreProfile::CodecFullRangeToYCbCrRange(
            pVideoFormat->video_signal_description.video_full_range_flag);
        convCreateInfo.components = { VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
                                      VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY };
        convCreateInfo.xChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
        convCreateInfo.yChromaOffset = VK_CHROMA_LOCATION_MIDPOINT;
        convCreateInfo.chromaFilter = VK_FILTER_LINEAR;
        convCreateInfo.forceExplicitReconstruction = VK_FALSE;

        VkResult convResult = m_vkDevCtx->CreateSamplerYcbcrConversion(*m_vkDevCtx, &convCreateInfo, nullptr, &m_dpbYcbcrConversion);
        if (convResult == VK_SUCCESS) {
            imageSpecDpb.ycbcrConversion = m_dpbYcbcrConversion;
        }
    }

    if (m_surfaceMode == SurfaceMode::Context) {
        // A context's decodes write the device's surfaces: it keeps no images, only its jobs. The
        // jobs' statuses are read before their query pool is made again.
        ReadJobStatuses();
        result = m_jobPool->Configure(static_cast<uint32_t>(std::max(m_numDecodeImagesInFlight, 1)), videoProfile.GetProfile());
        if (result != VK_SUCCESS) {
            LOG_S_ERROR << "*** The decode jobs could not be made: " << result << " ***" << std::endl;
            m_videoSequenceResult = result;
            return -1;
        }
    } else {
        // A decode family without transfers: the copies run on the copy family, and the images both families
        // use are concurrent over the two. The frame-buffer mode copies to the linear images; a surface mode
        // also copies each shown surface into the frame buffer.
        m_copyOnSeparateQueue = ((m_surfaceMode != SurfaceMode::FrameBuffer) || (m_useTransferOperation == VK_TRUE)) &&
                                m_vkDevCtx->HasSeparateVideoDecodeCopyQueueFamily();
        if (m_copyOnSeparateQueue) {
            if (InitSeparateCopy() != VK_SUCCESS) {
                LOG_ERROR("No command pool or timeline for the copies on queue family %d\n",
                          m_vkDevCtx->GetVideoDecodeCopyQueueFamilyIdx());
                return -1;
            }
            m_copySharingFamilies = {(uint32_t)m_vkDevCtx->GetVideoDecodeQueueFamilyIdx(),
                                     (uint32_t)m_vkDevCtx->GetVideoDecodeCopyQueueFamilyIdx()};
            for (uint32_t i = 0; i < imageSpecsIndex; i++) {
                imageSpecs[i].createInfo.sharingMode = VK_SHARING_MODE_CONCURRENT;
                imageSpecs[i].createInfo.queueFamilyIndexCount = (uint32_t)m_copySharingFamilies.size();
                imageSpecs[i].createInfo.pQueueFamilyIndices = m_copySharingFamilies.data();
            }
            // The surfaces the copies read.
            if ((m_surfaceMode != SurfaceMode::FrameBuffer) &&
                (std::find(m_surfaceQueueFamilies.begin(), m_surfaceQueueFamilies.end(), m_copySharingFamilies[1]) ==
                 m_surfaceQueueFamilies.end())) {
                m_surfaceQueueFamilies.push_back(m_copySharingFamilies[1]);
            }
        }

        int32_t ret = m_videoFrameBuffer->InitImagePool(videoProfile.GetProfile(),
                                                        numDecodeSurfaces,
                                                        imageSpecsIndex,
                                                        imageSpecs,
                                                        m_vkDevCtx->GetVideoDecodeQueueFamilyIdx(),
                                                        m_numDecodeImagesToPreallocate);

        assert((uint32_t)ret == numDecodeSurfaces);
        if ((uint32_t)ret != numDecodeSurfaces) {
            LOG_ERROR("InitImagePool() ret(%d) != m_numDecodeSurfaces(%d)\n", ret, numDecodeSurfaces);
        }
    }

    if (m_dumpDecodeData) {
        LOG_S_INFO << "Allocating Video Device Memory" << std::endl
                  << "Allocating " << numDecodeSurfaces << " Num Decode Surfaces and "
                  << maxDpbSlotCount << " Video Device Memory Images for DPB " << std::endl
                  << imageExtent.width << " x " << imageExtent.height << std::endl;
    }

    const uint32_t maxDecodeFramesCount =
        std::max(numDecodeSurfaces, m_videoFrameBuffer ? m_videoFrameBuffer->GetCurrentNumberQueueSlots() : 0u);
    // There will be no more than VulkanVideoFrameBuffer::maxImages frames in the queue.
    m_decodeFramesData.resize(std::max<uint32_t>(maxDecodeFramesCount, VulkanVideoFrameBuffer::maxImages));

    int32_t availableBuffers = (int32_t)m_decodeFramesData.GetBitstreamBuffersQueue().
                                                      GetAvailableNodesNumber();
    if (availableBuffers < m_numBitstreamBuffersToPreallocate) {

        uint32_t allocateNumBuffers = std::min<uint32_t>(
                m_decodeFramesData.GetBitstreamBuffersQueue().GetMaxNodes(),
                (m_numBitstreamBuffersToPreallocate - availableBuffers));

        allocateNumBuffers = std::min<uint32_t>(allocateNumBuffers,
                m_decodeFramesData.GetBitstreamBuffersQueue().GetFreeNodesNumber());

        for (uint32_t i = 0; i < allocateNumBuffers; i++) {

            VkSharedBaseObj<VulkanBitstreamBufferImpl> bitstreamBuffer;
            VkDeviceSize allocSize = std::max<VkDeviceSize>(m_maxStreamBufferSize, 2 * 1024 * 1024);

            result = VulkanBitstreamBufferImpl::Create(m_vkDevCtx,
                    m_vkDevCtx->GetVideoDecodeQueueFamilyIdx(),
                    VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR |
                        (m_syncTestBitstreamCopy ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0),
                    allocSize,
                    videoCapabilities.minBitstreamBufferOffsetAlignment,
                    videoCapabilities.minBitstreamBufferSizeAlignment,
                    nullptr, 0, bitstreamBuffer);
            assert(result == VK_SUCCESS);
            if (result != VK_SUCCESS) {
                LOG_ERROR("VulkanBitstreamBufferImpl::Create() result: 0x%x\n", result);
                break;
            }

            int32_t nodeAddedWithIndex = m_decodeFramesData.GetBitstreamBuffersQueue().
                                                 AddNodeToPool(bitstreamBuffer, false);
            if (nodeAddedWithIndex < 0) {
                assert(!"Could not add the new node to the pool");
                break;
            }
        }
    }

    // The slot mapper takes the sequence's DPB slots. A sequence that updates the current one keeps
    // the pictures the slots hold, and a larger slot count adds slots.
    if ((m_slotMap != nullptr) && (m_slotMapCodec != pVideoFormat->codec)) {
        vvsDpbMapDestroy(m_slotMap, nullptr);
        m_slotMap = nullptr;
    }
    if (m_slotMap == nullptr) {
        const VvsDpbMapCreateInfo slotMapInfo = {pVideoFormat->codec, VVS_DPB_MAX_SLOTS};
        if (vvsDpbMapCreate(&slotMapInfo, nullptr, &m_slotMap) != VK_SUCCESS) {
            LOG_ERROR("StartVideoSequence(): the DPB slot mapper could not be created\n");
            return -1;
        }
        m_slotMapCodec = pVideoFormat->codec;
    }
    // A new session has no active slot: the slots start over, and the pictures they held cannot be
    // referenced again until they are decoded again, in whichever mode the producer asked for.
    if (sessionRecreated) {
        for (uint32_t slot = 0; slot < VVS_DPB_MAX_SLOTS; slot++) {
            const uint32_t held = vvsDpbMapGetSlotSurface(m_slotMap, slot);
            if ((held != VVS_DPB_MAP_NO_SURFACE) && (m_staleReferences.insert(held).second)) {
                m_pendingReleases.push_back(held);
            }
        }
    }
    const bool keepSlots = pVideoFormat->sequenceUpdate && !sessionRecreated;
    // The stream's slots, at most the session's; a producer that does not say (zero) gets the
    // session's.
    const uint32_t sessionSlots = m_videoSession->GetMaxDpbSlots();
    const uint32_t mapSlots = (pVideoFormat->maxNumDpbSlots != 0) ? std::min(pVideoFormat->maxNumDpbSlots, sessionSlots) : sessionSlots;
    if (vvsDpbMapConfigure(m_slotMap, mapSlots, keepSlots ? VK_TRUE : VK_FALSE, nullptr) != VK_SUCCESS) {
        LOG_ERROR("StartVideoSequence(): %u DPB slots are more than a session has\n", mapSlots);
        return -1;
    }

    // Save the original config
    m_videoFormat = *pVideoFormat;
    return numDecodeSurfaces;
}

bool VkVideoDecoder::UpdatePictureParameters(VkSharedBaseObj<StdVideoPictureParametersSet>& pictureParametersObject,
                                             VkSharedBaseObj<VkVideoRefCountBase>& client)
{
    if (pictureParametersObject) {
        bool isId = false;
        const std::array<int32_t, 4> key = {int32_t(pictureParametersObject->GetStdType()),
                                            pictureParametersObject->GetVpsId(isId),
                                            pictureParametersObject->GetSpsId(isId),
                                            pictureParametersObject->GetPpsId(isId)};
        m_pictureParametersSets[key] = pictureParametersObject;
    }

    const VkParserVideoPictureParameters* const previous = m_currentPictureParameters.get();
    VkResult result = VkParserVideoPictureParameters::AddPictureParameters(m_vkDevCtx,
                                                                           m_videoSession,
                                                                           pictureParametersObject,
                                                                           m_currentPictureParameters);
    if (m_currentPictureParameters.get() != previous) {
        TrackPictureParameters(m_currentPictureParameters);
    }

    client = m_currentPictureParameters;
    return (result == VK_SUCCESS);
}

void VkVideoDecoder::TrackPictureParameters(const VkSharedBaseObj<VkParserVideoPictureParameters>& pictureParameters)
{
    m_pictureParametersObjects.erase(std::remove_if(m_pictureParametersObjects.begin(), m_pictureParametersObjects.end(),
                                                    [](const std::weak_ptr<VkParserVideoPictureParameters>& made) {
                                                        return made.expired();
                                                    }),
                                     m_pictureParametersObjects.end());
    m_pictureParametersObjects.push_back(pictureParameters);
}

VkSharedBaseObj<VkVideoRefCountBase> VkVideoDecoder::FindPictureParametersSet(const StdVideoPictureParametersSet* set) const
{
    if (set != nullptr) {
        for (const auto& entry : m_pictureParametersSets) {
            if (entry.second.get() == set) {
                return entry.second;
            }
        }
    }
    return nullptr;
}

bool VkVideoDecoder::RecordSyncTestBitstreamCopy(VkCommandBuffer commandBuffer, uint32_t slotId,
                                                 const VkSharedBaseObj<VulkanBitstreamBuffer>& source,
                                                 VkVideoDecodeInfoKHR& decodeInfo)
{
    if ((m_vkDevCtx->GetVideoDecodeQueueFlag() & VK_QUEUE_TRANSFER_BIT) == 0) {
        LOG_ERROR("--syncTestBitstreamCopy needs a decode queue family with VK_QUEUE_TRANSFER_BIT\n");
        m_syncTestBitstreamCopy = false;
        return false;
    }

    const VkDeviceSize copySize = decodeInfo.srcBufferRange;
    // vkCmdFillBuffer writes whole 32-bit words.
    const VkDeviceSize fillSize = (copySize + 3) & ~VkDeviceSize(3);

    if (slotId >= m_syncTestBitstreamBuffers.size()) {
        m_syncTestBitstreamBuffers.resize(slotId + 1);
    }
    VkSharedBaseObj<VulkanBitstreamBufferImpl>& copyBuffer = m_syncTestBitstreamBuffers[slotId];
    if (!copyBuffer || (copyBuffer->GetMaxSize() < fillSize)) {
        VkSharedBaseObj<VulkanBitstreamBufferImpl> newBuffer;
        const VkResult result = VulkanBitstreamBufferImpl::Create(m_vkDevCtx,
                m_vkDevCtx->GetVideoDecodeQueueFamilyIdx(),
                VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                std::max<VkDeviceSize>(fillSize, m_maxStreamBufferSize),
                source->GetOffsetAlignment(), source->GetSizeAlignment(), nullptr, 0, newBuffer);
        if (result != VK_SUCCESS) {
            LOG_ERROR("--syncTestBitstreamCopy: VulkanBitstreamBufferImpl::Create() result: 0x%x\n", result);
            return false;
        }
        copyBuffer = newBuffer;
    }

    // A non-compliant driver may read the bitstream through the buffer's host mapping when
    // vkCmdDecodeVideoKHR is recorded, rather than when the decode executes. Writing the copy
    // buffer on the host first keeps this test about the transfer/decode ordering only. The
    // slot's command buffer is being re-recorded, so its previous decode has completed.
    // --syncTestGpuOnlyBitstream leaves the write to the transfer commands alone.
    if (!m_syncTestGpuOnlyBitstream &&
        (copyBuffer->CopyDataFromBuffer(source, decodeInfo.srcBufferOffset, 0, copySize) < 0)) {
        LOG_ERROR("--syncTestBitstreamCopy: the host copy of the bitstream failed\n");
        return false;
    }

    const VkBuffer srcBuffer = decodeInfo.srcBuffer;
    const VkBuffer dstBuffer = copyBuffer->GetBuffer();

    // The parser wrote the source on the host. The slot's previous decode read the copy buffer.
    const VkBufferMemoryBarrier2KHR toTransfer[2] = {
        { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2_KHR, nullptr,
          VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_WRITE_BIT_KHR,
          VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, VK_ACCESS_2_TRANSFER_READ_BIT_KHR,
          VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
          srcBuffer, decodeInfo.srcBufferOffset, copySize },
        { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2_KHR, nullptr,
          VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, VK_ACCESS_2_NONE_KHR,
          VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
          VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
          dstBuffer, 0, VK_WHOLE_SIZE },
    };
    VkDependencyInfoKHR dependencyInfo = { VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR };
    dependencyInfo.bufferMemoryBarrierCount = 2;
    dependencyInfo.pBufferMemoryBarriers = toTransfer;
    m_vkDevCtx->CmdPipelineBarrier2KHR(commandBuffer, &dependencyInfo);

    // A decode that starts before the copy below completes reads this pattern.
    m_vkDevCtx->CmdFillBuffer(commandBuffer, dstBuffer, 0, fillSize, 0xA5A5A5A5u);

    const VkBufferMemoryBarrier2KHR fillToCopy = {
        VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2_KHR, nullptr,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
        dstBuffer, 0, fillSize };
    dependencyInfo.bufferMemoryBarrierCount = 1;
    dependencyInfo.pBufferMemoryBarriers = &fillToCopy;
    m_vkDevCtx->CmdPipelineBarrier2KHR(commandBuffer, &dependencyInfo);

    const VkBufferCopy region = { decodeInfo.srcBufferOffset, 0, copySize };
    m_vkDevCtx->CmdCopyBuffer(commandBuffer, srcBuffer, dstBuffer, 1, &region);

    const VkBufferMemoryBarrier2KHR copyToDecode = {
        VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2_KHR, nullptr,
        VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
        VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
        dstBuffer, 0, fillSize };
    dependencyInfo.pBufferMemoryBarriers = &copyToDecode;
    m_vkDevCtx->CmdPipelineBarrier2KHR(commandBuffer, &dependencyInfo);

    decodeInfo.srcBuffer = dstBuffer;
    decodeInfo.srcBufferOffset = 0;
    return true;
}

int VkVideoDecoder::CopyOptimalToLinearImage(VkCommandBuffer& commandBuffer,
                                             const VkVideoPictureResourceInfoKHR& srcPictureResource,
                                             const VulkanVideoFrameBuffer::PictureResourceInfo& srcPictureResourceInfo,
                                             VkImageLayout srcDecodeLayout,
                                             const VkVideoPictureResourceInfoKHR& dstPictureResource,
                                             const VulkanVideoFrameBuffer::PictureResourceInfo& dstPictureResourceInfo,
                                             const VulkanVideoFrameBuffer::FrameSynchronizationInfo* )

{
    // Bind memory for the image.
    const VkMpFormatInfo* mpInfo = YcbcrVkFormatInfo(srcPictureResourceInfo.imageFormat);

    // Currently formats that have more than 2 output planes are not supported. 444 formats have a shared CbCr planes in all current tests
    assert((mpInfo->vkPlaneFormat[2] == VK_FORMAT_UNDEFINED) && (mpInfo->vkPlaneFormat[3] == VK_FORMAT_UNDEFINED));

    // Copy src buffer to image.
    VkImageCopy copyRegion[3];
    memset(&copyRegion, 0, sizeof(copyRegion));

    // Use display area to account for frame cropping. An AV1 picture has a size of its own, which
    // changes inside the sequence: the extent it was decoded at.
    const bool av1 = (m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR);
    const int32_t displayWidth = av1 ? (int32_t)srcPictureResource.codedExtent.width
                                     : (m_videoFormat.display_area.right - m_videoFormat.display_area.left);
    const int32_t displayHeight = av1 ? (int32_t)srcPictureResource.codedExtent.height
                                      : (m_videoFormat.display_area.bottom - m_videoFormat.display_area.top);

    // Luma plane (Y)
    copyRegion[0].srcOffset.x = m_videoFormat.display_area.left;
    copyRegion[0].srcOffset.y = m_videoFormat.display_area.top;
    copyRegion[0].extent.width = displayWidth;
    copyRegion[0].extent.height = displayHeight;
    copyRegion[0].extent.depth = 1;
    copyRegion[0].srcSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    copyRegion[0].srcSubresource.mipLevel = srcPictureResourceInfo.baseMipLevel;
    copyRegion[0].srcSubresource.baseArrayLayer = srcPictureResourceInfo.baseArrayLayer;
    copyRegion[0].srcSubresource.layerCount = 1;
    copyRegion[0].dstSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_0_BIT;
    copyRegion[0].dstSubresource.mipLevel = dstPictureResourceInfo.baseMipLevel;
    copyRegion[0].dstSubresource.baseArrayLayer = dstPictureResourceInfo.baseArrayLayer;
    copyRegion[0].dstSubresource.layerCount = 1;

    // Chroma plane (UV) with subsampling
    copyRegion[1].srcOffset.x = m_videoFormat.display_area.left;
    copyRegion[1].srcOffset.y = m_videoFormat.display_area.top;
    copyRegion[1].extent.width = displayWidth;
    copyRegion[1].extent.height = displayHeight;
    if (mpInfo->planesLayout.secondaryPlaneSubsampledX != 0) {
        copyRegion[1].srcOffset.x = (copyRegion[1].srcOffset.x + 1) / 2;
        copyRegion[1].extent.width = (copyRegion[1].extent.width + 1) / 2;
    }
    if (mpInfo->planesLayout.secondaryPlaneSubsampledY != 0) {
        copyRegion[1].srcOffset.y = (copyRegion[1].srcOffset.y + 1) / 2;
        copyRegion[1].extent.height = (copyRegion[1].extent.height + 1) / 2;
    }
    copyRegion[1].extent.depth = 1;
    copyRegion[1].srcSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    copyRegion[1].srcSubresource.mipLevel = srcPictureResourceInfo.baseMipLevel;
    copyRegion[1].srcSubresource.baseArrayLayer = srcPictureResourceInfo.baseArrayLayer;
    copyRegion[1].srcSubresource.layerCount = 1;
    copyRegion[1].dstSubresource.aspectMask = VK_IMAGE_ASPECT_PLANE_1_BIT;
    copyRegion[1].dstSubresource.mipLevel = dstPictureResourceInfo.baseMipLevel;
    copyRegion[1].dstSubresource.baseArrayLayer = dstPictureResourceInfo.baseArrayLayer;
    copyRegion[1].dstSubresource.layerCount = 1;

    // The decode left the source picture in srcDecodeLayout (VIDEO_DECODE_DPB_KHR for the setup
    // picture, VIDEO_DECODE_DST_KHR for a separate output); the copy reads it in TRANSFER_SRC_OPTIMAL
    // and gives it back in srcDecodeLayout, the layout the frame buffer records for it. The linear
    // image is written and left in GENERAL, the layout host access needs; its
    // dstPictureResourceInfo.currentImageLayout is the layout it had before (UNDEFINED at first).
    // On the copy family (m_copyOnSeparateQueue) the semaphores between the decode and the copy order
    // them, and the barriers name only stages of the copy family.
    const VkImageSubresourceRange srcRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, srcPictureResourceInfo.baseArrayLayer, 1};
    const VkImageSubresourceRange dstRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, dstPictureResourceInfo.baseArrayLayer, 1};
    const VkPipelineStageFlags2KHR decodeStage =
        m_copyOnSeparateQueue ? VK_PIPELINE_STAGE_2_NONE_KHR : VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
    const VkAccessFlags2KHR decodeWriteAccess = m_copyOnSeparateQueue ? 0 : VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
    const VkAccessFlags2KHR decodeAccess =
        m_copyOnSeparateQueue ? 0 : (VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
    const VkImageMemoryBarrier2KHR beforeCopy[2] = {
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, nullptr,
         decodeStage, decodeWriteAccess,
         VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, VK_ACCESS_2_TRANSFER_READ_BIT_KHR,
         srcDecodeLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
         VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, srcPictureResourceInfo.image, srcRange},
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, nullptr,
         VK_PIPELINE_STAGE_2_NONE_KHR, 0,
         VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
         dstPictureResourceInfo.currentImageLayout, VK_IMAGE_LAYOUT_GENERAL,
         VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dstPictureResourceInfo.image, dstRange},
    };
    VkDependencyInfoKHR dependencyInfo{VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
    dependencyInfo.imageMemoryBarrierCount = 2;
    dependencyInfo.pImageMemoryBarriers = beforeCopy;
    m_vkDevCtx->CmdPipelineBarrier2KHR(commandBuffer, &dependencyInfo);

    m_vkDevCtx->CmdCopyImage(commandBuffer, srcPictureResourceInfo.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                    dstPictureResourceInfo.image, VK_IMAGE_LAYOUT_GENERAL,
                                    (uint32_t)2, copyRegion);

    // The source goes back to the decodes that reference it; the copy's writes become visible to the
    // host that reads the linear image.
    const VkImageMemoryBarrier2KHR afterCopy[2] = {
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, nullptr,
         VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, 0,
         decodeStage, decodeAccess,
         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, srcDecodeLayout,
         VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, srcPictureResourceInfo.image, srcRange},
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, nullptr,
         VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
         VK_PIPELINE_STAGE_2_HOST_BIT_KHR, VK_ACCESS_2_HOST_READ_BIT_KHR,
         VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
         VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dstPictureResourceInfo.image, dstRange},
    };
    dependencyInfo.pImageMemoryBarriers = afterCopy;
    m_vkDevCtx->CmdPipelineBarrier2KHR(commandBuffer, &dependencyInfo);

    return 0;
}

/* Records and submits the decode of one picture: binds the packet's pictures to its DPB slots,
 * records the decode and submits it. Returns VK_SUCCESS with the picture's frame-complete
 * timeline value in pResult, or the error that stopped it.
 */
VkResult VkVideoDecoder::SubmitPicture(const vk::video::dec::DecodePacket& packet, vk::video::dec::SubmitResult* pResult)
{
    if (!m_videoSession) {
        assert(!"Decoder not initialized!");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    // In a surface mode the slot mapper and the decode see device surfaces: the packet's producer ids
    // become surface ids, and the slot changes are reported back in producer ids.
    const bool surfaceMode = (m_surfaceMode != SurfaceMode::FrameBuffer);
    vk::video::dec::DecodePacket surfacePacket;
    SurfaceJob surfaceJob;
    if (surfaceMode) {
        const VkResult translated = TranslatePacketSurfaces(packet, surfacePacket, surfaceJob);
        if (translated != VK_SUCCESS) {
            return translated;
        }
    }

    // A picture that references one decoded before the session was recreated has no reference to
    // decode from: no slot of the new session holds it.
    const vk::video::dec::DecodePacket& slotPacket = surfaceMode ? surfacePacket : packet;
    uint32_t stale = vk::video::dec::NoSurface;
    if (ReferencesStalePicture(slotPacket, &stale)) {
        LOG_ERROR("SubmitPicture(): picture %u references a picture decoded before the session was recreated (%u)\n",
                  packet.picture.target, stale);
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    // The packet's pictures in DPB slots, its bitstream, and the decode's Vulkan structures.
    vk::video::dec::BoundSlots boundSlots(slotPacket, m_slotMap);
    if (boundSlots.Result() != VK_SUCCESS) {
        LOG_ERROR("SubmitPicture(): the DPB slot mapper refused picture %u (%d)\n", packet.picture.target,
                  (int)boundSlots.Result());
        return boundSlots.Result();
    }
    boundSlots.ReportSlotChanges(pResult);
    // The target is decoded under the current session, and the slots of the session before are
    // reported released.
    m_staleReferences.erase(slotPacket.picture.target);
    while (!m_pendingReleases.empty() && (pResult != nullptr) && (pResult->releasedSurfaceCount < vk::video::dec::MaxBoundSlots)) {
        const uint32_t released = m_pendingReleases.back();
        m_pendingReleases.pop_back();
        bool listed = (released == slotPacket.picture.target);
        for (uint32_t i = 0; i < pResult->releasedSurfaceCount; i++) {
            listed = listed || (pResult->releasedSurfaces[i] == released);
        }
        if (!listed) {
            pResult->releasedSurfaces[pResult->releasedSurfaceCount++] = released;
        }
    }
    if (surfaceMode) {
        if ((pResult != nullptr) && pResult->targetInSlot) {
            m_slotSurfaces[surfacePacket.picture.target] = surfaceJob.target;
        }
        for (uint32_t i = 0; (pResult != nullptr) && (i < pResult->releasedSurfaceCount); i++) {
            const vk::video::dec::SurfaceId released = pResult->releasedSurfaces[i];
            m_slotSurfaces.erase(released);
            const auto producer = m_surfaceProducers.find(released);
            pResult->releasedSurfaces[i] = (producer != m_surfaceProducers.end()) ? producer->second : vk::video::dec::NoSurface;
            if (producer != m_surfaceProducers.end()) {
                m_surfaceProducers.erase(producer);
            }
        }
        for (uint32_t i = 0; i < boundSlots.referenceCount; i++) {
            const auto held = m_slotSurfaces.find(boundSlots.referenceSurfaces[i]);
            surfaceJob.references.push_back((held != m_slotSurfaces.end()) ? held->second
                                                                           : m_decodeDevice->FindSurface(boundSlots.referenceSurfaces[i]));
            if (!surfaceJob.references.back()) {
                LOG_ERROR("SubmitPicture(): reference surface %u of picture %u is gone\n", boundSlots.referenceSurfaces[i],
                          packet.picture.target);
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        }
        // A surface without DPB usage (GetSurfaceUsage) is never a DPB slot: such surfaces are decoded
        // with the context DPB.
        if (!m_contextDpb) {
            const auto noDpb = [](const std::shared_ptr<vk::video::dec::DecodeSurface>& surface) {
                return surface && ((surface->usage & VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR) == 0);
            };
            bool refused = (boundSlots.SetupSlot() != nullptr) && noDpb(surfaceJob.target);
            for (const std::shared_ptr<vk::video::dec::DecodeSurface>& reference : surfaceJob.references) {
                refused = refused || noDpb(reference);
            }
            if (refused) {
                LOG_ERROR("SubmitPicture(): picture %u needs a DPB slot in a surface without DPB usage\n", packet.picture.target);
                return VK_ERROR_FORMAT_NOT_SUPPORTED;
            }
        }
        if (m_contextDpb && (boundSlots.SetupSlot() == nullptr)) {
            LOG_ERROR("SubmitPicture(): picture %u has no DPB slot for the context DPB\n", packet.picture.target);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }
    const int32_t numGopReferenceSlots = static_cast<int32_t>(boundSlots.referenceCount);
    VkSharedBaseObj<VulkanBitstreamBuffer> bitstreamData(packet.bitstream.buffer);

    VkVideoDecodeInfoKHR decodeFrameInfo = { VK_STRUCTURE_TYPE_VIDEO_DECODE_INFO_KHR };
    decodeFrameInfo.pNext = boundSlots.CodecPictureInfo();
    decodeFrameInfo.dstPictureResource.sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
    decodeFrameInfo.pSetupReferenceSlot = boundSlots.SetupSlot();
    decodeFrameInfo.referenceSlotCount = boundSlots.referenceCount;
    decodeFrameInfo.pReferenceSlots = boundSlots.ReferenceSlots();

    // What the frame buffer records for the picture. The decode adds the picture's layer and its
    // field synchronization.
    VkParserDecodePictureInfo decodePictureInfo = VkParserDecodePictureInfo();
    decodePictureInfo.displayWidth = packet.picture.displayWidth;
    decodePictureInfo.displayHeight = packet.picture.displayHeight;
    decodePictureInfo.pictureIndex = static_cast<int32_t>(packet.picture.target);
    decodePictureInfo.flags = packet.picture.flags;
    decodePictureInfo.decodePicCount = packet.picture.decodePicCount;
    decodePictureInfo.timestamp = packet.picture.timestamp;
    decodePictureInfo.frameSyncinfo = packet.picture.frameSyncInfo;
    decodePictureInfo.viewId = packet.picture.viewId;

    assert((m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) ||
           (decodePictureInfo.flags.applyFilmGrain == VK_FALSE));

    // The index of the decode's command buffer and of the per-decode state: the frame buffer index
    // of the picture, or for a context without a frame buffer the job the job pool gives it.
    const bool contextMode = (m_surfaceMode == SurfaceMode::Context);
    int32_t currPicIdx = static_cast<int32_t>(packet.picture.target);
    if (contextMode) {
        uint32_t job = 0;
        const VkResult acquired = m_jobPool->Acquire(&job);
        if (acquired != VK_SUCCESS) {
            return acquired;
        }
        currPicIdx = static_cast<int32_t>(job);
        // The job's previous decode is complete: its status is read before the job's query slot is
        // reset, and its surfaces go.
        if (static_cast<size_t>(currPicIdx) < m_jobSurfaces.size()) {
            ReadJobStatus(m_jobSurfaces[currPicIdx]);
            m_jobSurfaces[currPicIdx] = SurfaceJob();
        }
    } else {
        assert((uint32_t)currPicIdx < m_videoFrameBuffer->GetCurrentNumberQueueSlots());
    }

    int32_t picNumInDecodeOrder = (int32_t)(uint32_t)m_decodePicCount;
    if (m_dumpDecodeData) {
        LOG_S_INFO << "currPicIdx: " << currPicIdx << ", currentVideoQueueIndx: " << m_currentVideoQueueIndx << ", decodePicCount: " << m_decodePicCount << std::endl;
    }
    if (!contextMode) {
        m_videoFrameBuffer->SetPicNumInDecodeOrder(currPicIdx, picNumInDecodeOrder);
    }

    NvVkDecodeFrameDataSlot frameDataSlot{};
    int32_t retPicIdx = GetCurrentFrameData((uint32_t)currPicIdx, frameDataSlot);
    assert(retPicIdx == currPicIdx);

    if (retPicIdx != currPicIdx) {
        LOG_ERROR("SubmitPicture() retPicIdx(%d) != currPicIdx(%d)\n", retPicIdx, currPicIdx);
    }

    assert(bitstreamData->GetMaxSize() >= packet.bitstream.size);

    decodeFrameInfo.srcBuffer = bitstreamData->GetBuffer();
    assert(packet.bitstream.firstSliceIndex == 0);

    // Verify bitstream buffer alignment invariants.
    // The parser's buffer management (swapBitstreamBuffer / GetBitstreamBuffer) ensures:
    //   - Buffers are allocated with size rounded up to minBitstreamBufferSizeAlignment
    //   - Residual data is copied to offset 0 of a new aligned buffer
    //   - bitstreamDataOffset is 0 for H.264/H.265/AV1 (set in end_of_picture)
    //   - VP9 aligns offset in the parser (VulkanVP9Decoder.cpp:261)
    const VkDeviceSize sizeAlignment   = bitstreamData->GetSizeAlignment();
    const VkDeviceSize bufferMaxSize   = bitstreamData->GetMaxSize();

    // srcBufferOffset: must be 0 (H.264/H.265/AV1) or aligned (VP9).
    // These codecs don't use non-zero offsets in the parser's end_of_picture.
    VkDeviceSize srcOffset = packet.bitstream.offset;
    assert((srcOffset & (bitstreamData->GetOffsetAlignment() - 1)) == 0 &&
           "bitstreamDataOffset must be aligned to minBitstreamBufferOffsetAlignment");
    // Safety: force to 0 for codecs that should not have non-zero offset
    if (m_videoFormat.codec != VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) {
        if (srcOffset != 0) {
            LOG_WARN("bitstreamDataOffset=%zu is non-zero for non-VP9 codec, forcing to 0\n",
                    (size_t)srcOffset);
            srcOffset = 0;
        }
    }

    // srcBufferRange is rounded up to minBitstreamBufferSizeAlignment. The parser clears the bytes
    // that follow the picture up to that size before the picture reaches the decoder
    // (prepareNextBitstreamBuffer), so the range holds no start code of the next picture.
    // VP9 aligns its offset in the parser (VulkanVP9Decoder.cpp).
    const VkDeviceSize srcRange = packet.bitstream.size;
    VkDeviceSize alignedRange = (srcRange + (sizeAlignment - 1)) & ~(sizeAlignment - 1);
    if (srcOffset + alignedRange > bufferMaxSize) {
        alignedRange = bufferMaxSize - srcOffset;
    }

    decodeFrameInfo.srcBufferOffset = srcOffset;
    decodeFrameInfo.srcBufferRange  = alignedRange;

    VkVideoBeginCodingInfoKHR decodeBeginInfo = { VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR };

    decodeBeginInfo.videoSession = m_videoSession->GetVideoSession();

    assert(decodeFrameInfo.srcBuffer);
    const VkBufferMemoryBarrier2KHR bitstreamBufferMemoryBarrier = {
        VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2_KHR,
        nullptr,
        VK_PIPELINE_STAGE_2_HOST_BIT,          // srcStageMask: HOST_WRITE requires HOST stage (VUID-03917)
        VK_ACCESS_2_HOST_WRITE_BIT_KHR,
        VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
        VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR,
        VK_QUEUE_FAMILY_IGNORED,  // srcQueueFamilyIndex - no ownership transfer
        VK_QUEUE_FAMILY_IGNORED,  // dstQueueFamilyIndex - no ownership transfer
        decodeFrameInfo.srcBuffer,
        decodeFrameInfo.srcBufferOffset,
        decodeFrameInfo.srcBufferRange
    };

    uint32_t baseArrayLayer = (m_useImageArray || m_useImageViewArray) ? currPicIdx : 0;
    const VkImageMemoryBarrier2KHR dpbBarrierTemplates[1] = {
        { // VkImageMemoryBarrier

            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, // VkStructureType sType
            nullptr, // const void*     pNext
            // The picture may still be read or written by an earlier decode on this queue: its layout
            // transition waits for those.
            VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, // VkPipelineStageFlags2KHR srcStageMask
            VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR, // VkAccessFlags2KHR        srcAccessMask
            VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, // VkPipelineStageFlags2KHR dstStageMask;
            VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR, // VkAccessFlags   dstAccessMask
            VK_IMAGE_LAYOUT_UNDEFINED, // VkImageLayout   oldLayout
            VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, // VkImageLayout   newLayout
            VK_QUEUE_FAMILY_IGNORED, // uint32_t   srcQueueFamilyIndex - no ownership transfer
            VK_QUEUE_FAMILY_IGNORED, // uint32_t   dstQueueFamilyIndex - no ownership transfer
            VkImage(), // VkImage         image;
            {
                // VkImageSubresourceRange   subresourceRange
                VK_IMAGE_ASPECT_COLOR_BIT, // VkImageAspectFlags aspectMask
                0, // uint32_t           baseMipLevel, set per picture below
                1, // uint32_t           levelCount
                baseArrayLayer, // uint32_t           baseArrayLayer
                1, // uint32_t           layerCount;
            } },
    };

    uint32_t numDpbBarriers = 0;
    // The references and the setup picture, and a separate output.
    VkImageMemoryBarrier2KHR imageBarriers[vk::video::dec::MaxBoundSlots + 1];

    VulkanVideoFrameBuffer::PictureResourceInfo dpbSetupPictureResourceInfo = VulkanVideoFrameBuffer::PictureResourceInfo();
    const int32_t setupSlotIndex = (boundSlots.SetupSlot() != nullptr) ? boundSlots.SetupSlot()->slotIndex : -1;
    if (surfaceMode) {
        // The setup picture: the target surface, or the context DPB's layer of its slot.
        if (m_contextDpb) {
            dpbSetupPictureResourceInfo.image = m_contextDpbImage->GetImage();
            dpbSetupPictureResourceInfo.imageFormat = m_contextDpbImage->GetImageCreateInfo().format;
            dpbSetupPictureResourceInfo.currentImageLayout = m_contextDpbLayouts[setupSlotIndex];
            dpbSetupPictureResourceInfo.baseArrayLayer = static_cast<uint32_t>(setupSlotIndex);
            boundSlots.setupResource.imageViewBinding = m_contextDpbViews[setupSlotIndex]->GetImageView();
            m_contextDpbLayouts[setupSlotIndex] = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
        } else {
            dpbSetupPictureResourceInfo.image = surfaceJob.target->image->GetImage();
            dpbSetupPictureResourceInfo.imageFormat = surfaceJob.target->format;
            dpbSetupPictureResourceInfo.currentImageLayout = surfaceJob.target->Layout();
            dpbSetupPictureResourceInfo.baseArrayLayer = surfaceJob.target->arrayLayer;
            boundSlots.setupResource.imageViewBinding = surfaceJob.target->view->GetImageView();
            surfaceJob.target->SetLayout(VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR);
        }
        boundSlots.setupResource.baseArrayLayer = 0;
    } else {
        int resourceIndexDpb = m_videoFrameBuffer->GetCurrentImageResourceByIndex(
                                                              currPicIdx,
                                                              m_imageSpecsIndex.decodeDpb,
                                                              &boundSlots.setupResource,
                                                              &dpbSetupPictureResourceInfo,
                                                              VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR);

        if (currPicIdx != resourceIndexDpb) {
            assert(!"GetImageResourcesByIndex has failed");
        }
    }

    boundSlots.setupResource.codedOffset = { 0, 0 }; // FIXME: This parameter must to be adjusted based on the interlaced mode.
    // A VP9 or AV1 picture has a size of its own, which changes inside the sequence and which the
    // packet parser sets for the picture and each of its references. The other codecs code the
    // sequence's.
    const bool pictureHasOwnExtent = (m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) ||
                                     (m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR);
    if (!pictureHasOwnExtent) {
        boundSlots.setupResource.codedExtent = m_codedExtent;
    }

    // A surface can come to the setup picture in any layout: a surface the producer used as a
    // film-grain output is in VIDEO_DECODE_DST, and the frame output may have read it since. The frame
    // buffer gives its own images as UNDEFINED or in the DPB layout.
    const bool setupNeedsTransition = surfaceMode
                                          ? (dpbSetupPictureResourceInfo.currentImageLayout != VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR)
                                          : (dpbSetupPictureResourceInfo.currentImageLayout == VK_IMAGE_LAYOUT_UNDEFINED);
    if (setupNeedsTransition) {
        imageBarriers[numDpbBarriers] = dpbBarrierTemplates[0];
        imageBarriers[numDpbBarriers].oldLayout = dpbSetupPictureResourceInfo.currentImageLayout;
        imageBarriers[numDpbBarriers].newLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
        imageBarriers[numDpbBarriers].image = dpbSetupPictureResourceInfo.image;
        imageBarriers[numDpbBarriers].subresourceRange.baseMipLevel = dpbSetupPictureResourceInfo.baseMipLevel;
        if (surfaceMode) {
            imageBarriers[numDpbBarriers].subresourceRange.baseArrayLayer = dpbSetupPictureResourceInfo.baseArrayLayer;
            if (dpbSetupPictureResourceInfo.currentImageLayout != VK_IMAGE_LAYOUT_UNDEFINED) {
                imageBarriers[numDpbBarriers].srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                imageBarriers[numDpbBarriers].srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            }
        }
        // The decode writes the setup picture and, for the second field of a frame, reads the first
        // field from the same picture as a reference.
        imageBarriers[numDpbBarriers].dstAccessMask = VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
        assert(imageBarriers[numDpbBarriers].image);
        numDpbBarriers++;
    }

    // Decoder's output picture resource, if enabled
    VkVideoPictureResourceInfoKHR* pOutputPictureResource = &decodeFrameInfo.dstPictureResource;
    // Decoder's output output picture resource info, if enabled
    VulkanVideoFrameBuffer::PictureResourceInfo currentOutputPictureResourceInfo = VulkanVideoFrameBuffer::PictureResourceInfo();
    const VulkanVideoFrameBuffer::PictureResourceInfo* pOutputPictureResourceInfo = &dpbSetupPictureResourceInfo;

    // If the implementation does not support dpb and output image coincide, use a separate image for the output.
    // Also, when FG is enabled and applied, the output is always used for the FG post-processed data.
    const bool useSeparateDecodeOutput = ((m_dpbAndOutputCoincide == VK_FALSE) ||
                                          (decodePictureInfo.flags.applyFilmGrain == VK_TRUE));

    // In a surface mode with a context DPB on a device without coincide output, the decode writes
    // the target surface as its output.
    const bool surfaceDistinctOutput = surfaceMode && m_contextDpb && (m_dpbAndOutputCoincide == VK_FALSE) &&
                                       (decodePictureInfo.flags.applyFilmGrain == VK_FALSE);
    if (surfaceMode && (useSeparateDecodeOutput || surfaceDistinctOutput)) {
        const std::shared_ptr<vk::video::dec::DecodeSurface>& outputSurface =
            surfaceJob.output ? surfaceJob.output : surfaceJob.target;
        currentOutputPictureResourceInfo.image = outputSurface->image->GetImage();
        currentOutputPictureResourceInfo.imageFormat = outputSurface->format;
        currentOutputPictureResourceInfo.currentImageLayout = outputSurface->Layout();
        currentOutputPictureResourceInfo.baseArrayLayer = outputSurface->arrayLayer;
        pOutputPictureResourceInfo = &currentOutputPictureResourceInfo;
        pOutputPictureResource->sType = VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR;
        pOutputPictureResource->imageViewBinding = outputSurface->view->GetImageView();
        pOutputPictureResource->baseArrayLayer = 0;
        pOutputPictureResource->codedOffset = {0, 0};
        pOutputPictureResource->codedExtent = pictureHasOwnExtent ? boundSlots.setupResource.codedExtent : m_codedExtent;
        outputSurface->SetLayout(VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR);
        if (currentOutputPictureResourceInfo.currentImageLayout != VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR) {
            imageBarriers[numDpbBarriers] = dpbBarrierTemplates[0];
            imageBarriers[numDpbBarriers].srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            imageBarriers[numDpbBarriers].srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            imageBarriers[numDpbBarriers].subresourceRange.baseArrayLayer = currentOutputPictureResourceInfo.baseArrayLayer;
            imageBarriers[numDpbBarriers].oldLayout = currentOutputPictureResourceInfo.currentImageLayout;
            imageBarriers[numDpbBarriers].newLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR;
            imageBarriers[numDpbBarriers].image = currentOutputPictureResourceInfo.image;
            imageBarriers[numDpbBarriers].subresourceRange.baseMipLevel = 0;
            imageBarriers[numDpbBarriers].dstAccessMask = VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
            numDpbBarriers++;
        }

    } else if (useSeparateDecodeOutput) {

        assert(m_useSeparateOutputImages != VK_FALSE);

        int resourceIndexOut = m_videoFrameBuffer->GetCurrentImageResourceByIndex(
                                                              currPicIdx,
                                                              m_imageSpecsIndex.decodeOut,
                                                              pOutputPictureResource,
                                                              &currentOutputPictureResourceInfo,
                                                              VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR);

        // When the pOutputPictureResource is set, the pOutputPictureResourceInfo is also needed.
        pOutputPictureResourceInfo = &currentOutputPictureResourceInfo;

        if (currPicIdx != resourceIndexOut) {
            assert(!"GetImageResourcesByIndex has failed");
        }

        pOutputPictureResource->codedOffset = { 0, 0 }; // FIXME: This parameter must to be adjusted based on the interlaced mode.
        if (!pictureHasOwnExtent) {
            pOutputPictureResource->codedExtent = m_codedExtent;
        } else {
            pOutputPictureResource->codedExtent = boundSlots.setupResource.codedExtent;
        }

        // For Output Distinct transition the image to DECODE_DST. The output is an image of its own: its
        // layer is the one its view names, not the picture's layer of a DPB array.
        if (pOutputPictureResourceInfo->currentImageLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
            imageBarriers[numDpbBarriers] = dpbBarrierTemplates[0];
            imageBarriers[numDpbBarriers].subresourceRange.baseArrayLayer = pOutputPictureResourceInfo->baseArrayLayer;
            imageBarriers[numDpbBarriers].oldLayout = pOutputPictureResourceInfo->currentImageLayout;
            imageBarriers[numDpbBarriers].newLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR;
            imageBarriers[numDpbBarriers].image = pOutputPictureResourceInfo->image;
            imageBarriers[numDpbBarriers].subresourceRange.baseMipLevel = pOutputPictureResourceInfo->baseMipLevel;
            imageBarriers[numDpbBarriers].dstAccessMask = VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
            assert(imageBarriers[numDpbBarriers].image);
            numDpbBarriers++;
        }

    } else {

        // For the Output Coincide, the DPB and destination output resources are the same.
        decodeFrameInfo.dstPictureResource = boundSlots.setupResource;

        // Also, when we are copying the output we need to know which layer is used for the current frame.
        // This is if a multi-layered image is used for the DPB and the output (since they coincide).
        decodePictureInfo.imageLayerIndex = boundSlots.setupResource.baseArrayLayer;

    }

    if (m_dumpDecodeData) {
        LOG_S_INFO << "currPicIdx: " << currPicIdx << ", OutInfo: " << pOutputPictureResource->codedExtent.width << " x "
                                                                   << pOutputPictureResource->codedExtent.height << " with layout "
                                                                   << ((pOutputPictureResourceInfo->currentImageLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR) ||
                                                                           (pOutputPictureResourceInfo->currentImageLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR) ? "OUT" : "INVALID")
                                                                   << std::endl;
    }

    VkVideoPictureResourceInfoKHR currentFilterOutPictureResource { VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR, nullptr};
    VulkanVideoFrameBuffer::PictureResourceInfo currentFilterOutPictureResourceInfo = VulkanVideoFrameBuffer::PictureResourceInfo();
    VkVideoPictureResourceInfoKHR* pFrameFilterOutResource = nullptr;
    VulkanVideoFrameBuffer::PictureResourceInfo* pFrameFilterOutResourceInfo = nullptr;
    if ((m_useTransferOperation == VK_TRUE) || (m_enableDecodeComputeFilter == VK_TRUE)) {
        pFrameFilterOutResource = &currentFilterOutPictureResource;
        pFrameFilterOutResourceInfo = &currentFilterOutPictureResourceInfo;
    }

    uint8_t filterOutImageSpecsIndex = (m_imageSpecsIndex.filterOut != InvalidImageTypeIdx) ?
                                            m_imageSpecsIndex.filterOut : m_imageSpecsIndex.linearOut ;

    if (filterOutImageSpecsIndex != InvalidImageTypeIdx) {

        // The compute filter writes its output in GENERAL, and the transfer copy writes the linear
        // image in GENERAL, the layout host access needs (CopyOptimalToLinearImage).
        int resourceIndexFilter = m_videoFrameBuffer->GetCurrentImageResourceByIndex(
                                                                 currPicIdx,
                                                                 filterOutImageSpecsIndex,
                                                                 pFrameFilterOutResource,
                                                                 pFrameFilterOutResourceInfo,
                                                                 VK_IMAGE_LAYOUT_GENERAL);

        if (currPicIdx != resourceIndexFilter) {
            assert(!"GetImageResourcesByIndex has failed");
        }

        // Track if filter output needs layout transition (used later in filter cmd buf)
        // Note: don't record the barrier here — the filter runs on the COMPUTE queue,
        // so the barrier must be in the filter's command buffer, not the decode's.
    }

    VulkanVideoFrameBuffer::PictureResourceInfo pictureResourcesInfo[vk::video::dec::MaxBoundSlots];
    memset(&pictureResourcesInfo[0], 0, sizeof(pictureResourcesInfo));
    const int8_t* pGopReferenceImagesIndexes = boundSlots.referencePictureIndexes;
    if (surfaceMode) {
        // The references: their surfaces, or the context DPB's layers of their slots.
        for (int32_t resId = 0; resId < numGopReferenceSlots; resId++) {
            const int32_t slot = boundSlots.ReferenceSlots()[resId].slotIndex;
            const std::shared_ptr<vk::video::dec::DecodeSurface>* pReference = nullptr;
            VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
            if (m_contextDpb) {
                pictureResourcesInfo[resId].image = m_contextDpbImage->GetImage();
                pictureResourcesInfo[resId].baseArrayLayer = static_cast<uint32_t>(slot);
                boundSlots.referenceResources[resId].imageViewBinding = m_contextDpbViews[slot]->GetImageView();
                layout = m_contextDpbLayouts[slot];
            } else {
                pReference = &surfaceJob.references[resId];
                pictureResourcesInfo[resId].image = (*pReference)->image->GetImage();
                pictureResourcesInfo[resId].baseArrayLayer = (*pReference)->arrayLayer;
                boundSlots.referenceResources[resId].imageViewBinding = (*pReference)->view->GetImageView();
                layout = (*pReference)->Layout();
            }
            boundSlots.referenceResources[resId].baseArrayLayer = 0;
            boundSlots.referenceResources[resId].codedOffset = {0, 0};
            if (!pictureHasOwnExtent) {
                boundSlots.referenceResources[resId].codedExtent = m_codedExtent;
            }
            // A picture referenced twice in one decode (both fields of a frame) needs one transition.
            if (layout != VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR) {
                imageBarriers[numDpbBarriers] = dpbBarrierTemplates[0];
                imageBarriers[numDpbBarriers].subresourceRange.baseArrayLayer = pictureResourcesInfo[resId].baseArrayLayer;
                imageBarriers[numDpbBarriers].oldLayout = layout;
                imageBarriers[numDpbBarriers].newLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
                imageBarriers[numDpbBarriers].image = pictureResourcesInfo[resId].image;
                imageBarriers[numDpbBarriers].subresourceRange.baseMipLevel = 0;
                numDpbBarriers++;
                if (pReference != nullptr) {
                    (*pReference)->SetLayout(VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR);
                    surfaceJob.transitioned.push_back(*pReference);
                } else {
                    m_contextDpbLayouts[slot] = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
                }
            }
        }
    } else if (numGopReferenceSlots != 0) {
        int dpbResourceIndex = m_videoFrameBuffer->GetImageResourcesByIndex(
                                                       numGopReferenceSlots,
                                                       pGopReferenceImagesIndexes,
                                                       m_imageSpecsIndex.decodeDpb,
                                                       boundSlots.referenceResources,
                                                       pictureResourcesInfo,
                                                       VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR);

        if (numGopReferenceSlots != dpbResourceIndex) {
            assert(!"GetImageResourcesByIndex has failed");
        }

        for (int32_t resId = 0; resId < numGopReferenceSlots; resId++) {
            // slotLayer requires NVIDIA specific extension VK_KHR_video_layers, not enabled, just yet.
            // pGopReferenceSlots[resId].slotLayerIndex = 0;
            // pictureResourcesInfo[resId].image can be a nullptr handle if the picture is not-existent.
            if (pictureResourcesInfo[resId].image && (pictureResourcesInfo[resId].currentImageLayout != VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR)) {
                imageBarriers[numDpbBarriers] = dpbBarrierTemplates[0];
                // The reference's layer of the image: the picture resource's baseArrayLayer is relative
                // to its view, which names the layer.
                imageBarriers[numDpbBarriers].subresourceRange.baseArrayLayer = pictureResourcesInfo[resId].baseArrayLayer;
                imageBarriers[numDpbBarriers].oldLayout = pictureResourcesInfo[resId].currentImageLayout;
                imageBarriers[numDpbBarriers].newLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
                imageBarriers[numDpbBarriers].image = pictureResourcesInfo[resId].image;
                imageBarriers[numDpbBarriers].subresourceRange.baseMipLevel = pictureResourcesInfo[resId].baseMipLevel;
                assert(imageBarriers[numDpbBarriers].image);
                numDpbBarriers++;
            }

            if (pictureResourcesInfo[resId].image != VK_NULL_HANDLE) {

                // A VP9 or AV1 reference keeps the size it was coded at, which the packet parser sets.
                if (!pictureHasOwnExtent) {
                    boundSlots.referenceResources[resId].codedExtent = m_codedExtent;
                }
                // FIXME: This parameter must to be adjusted based on the interlaced mode.
                boundSlots.referenceResources[resId].codedOffset = { 0, 0 };
            }

            if (m_dumpDecodeData) {
                LOG_S_INFO << "\tdpb: " << (int)boundSlots.referencePictureIndexes[resId]
                                       << ", DpbInfo: " << pOutputPictureResource->codedExtent.width << " x "
                                       << pOutputPictureResource->codedExtent.height << " with layout "
                                       << ((pictureResourcesInfo[resId].currentImageLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR) ? "DPB" : "INVALID")
                                       << std::endl;
            }
        }
    }

    // The pictures begin-coding binds: the reference slots, and the setup picture with slot index -1.
    decodeBeginInfo.referenceSlotCount = boundSlots.beginCodingSlotCount;
    decodeBeginInfo.pReferenceSlots = boundSlots.BeginCodingSlots();

    const bool h264 = (m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR);
    constexpr uint32_t maxSlots = vk::video::dec::MaxBoundSlots;
    VkVideoReferenceSlotInfoKHR beginSlots[2 * maxSlots];
    uint32_t retiredSlots = h264 ? boundSlots.ReleasedSlotMask() : 0;
    if (m_resetDecoder) {
        memset(m_h264DpbPictures, 0, sizeof(m_h264DpbPictures));
    } else if (retiredSlots) {
        for (uint32_t i = 0; i < decodeBeginInfo.referenceSlotCount; i++) {
            beginSlots[i] = decodeBeginInfo.pReferenceSlots[i];
            if (beginSlots[i].slotIndex >= 0) {
                retiredSlots &= ~(1u << beginSlots[i].slotIndex);
            }
        }
        for (uint32_t slot = 0; slot < maxSlots; slot++) {
            if ((retiredSlots & (1u << slot)) && m_h264DpbPictures[slot]) {
                beginSlots[decodeBeginInfo.referenceSlotCount++] = {
                    VK_STRUCTURE_TYPE_VIDEO_REFERENCE_SLOT_INFO_KHR, nullptr, (int32_t)slot, nullptr
                };
            }
        }
        decodeBeginInfo.pReferenceSlots = beginSlots;
    }

    m_imageSpecsIndex.displayOut = ((m_dpbAndOutputCoincide == VK_TRUE) &&
                                    !(decodePictureInfo.flags.applyFilmGrain == VK_TRUE)) ?
                                       m_imageSpecsIndex.decodeDpb :
                                       m_imageSpecsIndex.decodeOut;

    if (m_enableDecodeComputeFilter == VK_TRUE) {
        // If we are using the filter, then display the result after the filter
        m_imageSpecsIndex.filterIn = m_imageSpecsIndex.displayOut;
        m_imageSpecsIndex.displayOut = m_imageSpecsIndex.filterOut;
    }


    if (decodePictureInfo.flags.unpairedField) {
        // assert(pFrameSyncinfo->frameCompleteSemaphore == VkSemaphore());
        decodePictureInfo.flags.syncFirstReady = true;
    }
    // FIXME: the below sequence for interlaced synchronization.
    decodePictureInfo.flags.syncToFirstField = false;

    VulkanVideoFrameBuffer::FrameSynchronizationInfo frameSynchronizationInfo = VulkanVideoFrameBuffer::FrameSynchronizationInfo();
    frameSynchronizationInfo.hasFrameCompleteSignalFence = true;
    frameSynchronizationInfo.hasFrameCompleteSignalSemaphore = true;
    frameSynchronizationInfo.hasFilterSignalSemaphore = m_enableDecodeComputeFilter;
    frameSynchronizationInfo.hasFrameConsumerSignalSemaphore = false;
    // Always wait on the frame-complete fence before reusing a DPB slot.
    // This fence is signaled by the producer (decoder, or filter when enabled).
    frameSynchronizationInfo.syncOnFrameCompleteFence = true;
    frameSynchronizationInfo.imageSpecsIndex = m_imageSpecsIndex;

    decodeBeginInfo.videoSessionParameters = VK_NULL_HANDLE;
    // The parameters object the picture begins coding with: the picture holds it until it is done.
    VkSharedBaseObj<VkVideoRefCountBase> boundPictureParameters;
    if (!packet.parameterSets.inlineParameterSets) {
        if (m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
            VkSharedBaseObj<VkVideoRefCountBase> currentVkPictureParameters;
            bool valid = packet.parameterSets.pSps &&
                           packet.parameterSets.pSps->GetClientObject(currentVkPictureParameters);
            assert(valid);
            if (!valid) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            VkParserVideoPictureParameters* pOwnerPictureParameters =
                VkParserVideoPictureParameters::VideoPictureParametersFromBase(currentVkPictureParameters.get());

            assert(packet.parameterSets.pSps->GetStdType() == StdVideoPictureParametersSet::TYPE_AV1_SPS);
            assert(pOwnerPictureParameters);
            assert(m_currentPictureParameters);
            // Given for a previous session: the current object holds every set for this one.
            if (!pOwnerPictureParameters->IsForSession(m_videoSession)) {
                pOwnerPictureParameters = m_currentPictureParameters.get();
                currentVkPictureParameters = m_currentPictureParameters;
            }
            boundPictureParameters = currentVkPictureParameters;
            assert(pOwnerPictureParameters->GetId() <= m_currentPictureParameters->GetId());
            int32_t ret = pOwnerPictureParameters->FlushPictureParametersQueue(m_videoSession);
            assert(ret >= 0);
            if (!(ret >= 0)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            assert(pOwnerPictureParameters->HasAv1PpsId(0));

            decodeBeginInfo.videoSessionParameters = *pOwnerPictureParameters;
        } else if (m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR ||
                   m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {

            VkSharedBaseObj<VkVideoRefCountBase> currentVkPictureParameters;
            bool valid = packet.parameterSets.pPps &&
                           packet.parameterSets.pPps->GetClientObject(currentVkPictureParameters);
            assert(currentVkPictureParameters && valid);
            if (!(currentVkPictureParameters && valid)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            VkParserVideoPictureParameters* pOwnerPictureParameters =
                VkParserVideoPictureParameters::VideoPictureParametersFromBase(currentVkPictureParameters.get());
            assert(pOwnerPictureParameters);
            assert(m_currentPictureParameters);
            // Given for a previous session: the current object holds every set for this one.
            if (!pOwnerPictureParameters->IsForSession(m_videoSession)) {
                pOwnerPictureParameters = m_currentPictureParameters.get();
                currentVkPictureParameters = m_currentPictureParameters;
            }
            boundPictureParameters = currentVkPictureParameters;
            assert(pOwnerPictureParameters->GetId() <= m_currentPictureParameters->GetId());
            int32_t ret = pOwnerPictureParameters->FlushPictureParametersQueue(m_videoSession);
            assert(ret >= 0);
            if (!(ret >= 0)) {
                return VK_ERROR_INITIALIZATION_FAILED;
            }
            bool isSps = false;
            int32_t spsId = packet.parameterSets.pPps->GetSpsId(isSps);
            assert(!isSps);
            assert(spsId >= 0);
            assert(pOwnerPictureParameters->HasSpsId(spsId));
            bool isPps = false;
            int32_t ppsId = packet.parameterSets.pPps->GetPpsId(isPps);
            assert(isPps);
            assert(ppsId >= 0);
            assert(pOwnerPictureParameters->HasPpsId(ppsId));

            decodeBeginInfo.videoSessionParameters = *pOwnerPictureParameters;

            if (m_dumpDecodeData) {
                LOG_S_INFO << "Using object " << decodeBeginInfo.videoSessionParameters
                          << " with ID: (" << pOwnerPictureParameters->GetId() << ")"
                          << " for SPS: " << spsId << ", PPS: " << ppsId << std::endl;
            }
        }
    }

    VkSharedBaseObj<VulkanCommandBufferPool::PoolNode> filterCmdBuffer;
    if (m_enableDecodeComputeFilter) {

        m_yuvFilter->GetAvailablePoolNode(filterCmdBuffer);
        assert(filterCmdBuffer != nullptr);

        // Reset the filter command buffer state. The filter's pool node fence
        // is not signaled by the decoder, so syncWithHost=false.
        filterCmdBuffer->ResetCommandBuffer(false, "computeFilterPoolNode");
    }

    VulkanVideoFrameBuffer::ReferencedObjectsInfo referencedObjectsInfo(
        bitstreamData,
        FindPictureParametersSet(packet.parameterSets.pPps),
        FindPictureParametersSet(packet.parameterSets.pSps),
        FindPictureParametersSet(packet.parameterSets.pVps),
        filterCmdBuffer,
        boundPictureParameters);
    if (contextMode) {
        m_jobPool->Begin(static_cast<uint32_t>(currPicIdx), referencedObjectsInfo, &frameSynchronizationInfo);
    } else {
        int32_t retVal = m_videoFrameBuffer->QueuePictureForDecode(currPicIdx, &decodePictureInfo,
                                                                   &referencedObjectsInfo,
                                                                   &frameSynchronizationInfo);
        if (currPicIdx != retVal) {
            assert(!"QueuePictureForDecode has failed");
        }
        // The index's previous decode wrote the query slot this one resets.
        if (surfaceMode && (static_cast<size_t>(currPicIdx) < m_jobSurfaces.size())) {
            ReadJobStatus(m_jobSurfaces[currPicIdx]);
        }
    }

    assert(VK_NOT_READY == m_vkDevCtx->GetFenceStatus(*m_vkDevCtx, frameSynchronizationInfo.frameCompleteFence));

    VkFence frameCompleteFence = frameSynchronizationInfo.frameCompleteFence;
    VkSemaphore videoDecodeCompleteSemaphore = frameSynchronizationInfo.frameCompleteSemaphore;
    VkSemaphore  consumerCompleteSemaphore = frameSynchronizationInfo.consumerCompleteSemaphore;
    VkFence videoDecodeCompleteFence = frameCompleteFence;

    VkCommandBufferBeginInfo beginInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    beginInfo.pInheritanceInfo = nullptr;

    // A driver that writes VP9 session state on the host while it records a decode
    // (VulkanVideoDriverQuirks::vp9DecodeRecordAfterPreviousDecode): the previous picture is complete
    // before this one is recorded.
    if (m_driverQuirks.vp9DecodeRecordAfterPreviousDecode &&
        (m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) &&
        (m_lastCompleteSemaphore != VK_NULL_HANDLE) && (m_lastCompleteTimelineValue > 0)) {
        const VkSemaphoreWaitInfo waitInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1,
                                              &m_lastCompleteSemaphore, &m_lastCompleteTimelineValue};
        const VkResult waitResult = m_vkDevCtx->WaitSemaphores(*m_vkDevCtx, &waitInfo, gLongTimeout);
        if (waitResult != VK_SUCCESS) {
            LOG_ERROR("The previous VP9 picture did not complete (%d)\n", waitResult);
            return waitResult;
        }
    }

    m_vkDevCtx->BeginCommandBuffer(frameDataSlot.commandBuffer, &beginInfo);

    if (frameSynchronizationInfo.queryPool) {
        m_vkDevCtx->CmdResetQueryPool(frameDataSlot.commandBuffer, frameSynchronizationInfo.queryPool,
                                      frameSynchronizationInfo.startQueryId, frameSynchronizationInfo.numQueries);
    }

    if (m_syncTestBitstreamCopy) {
        // Transfer commands are only allowed outside the video coding scope.
        RecordSyncTestBitstreamCopy(frameDataSlot.commandBuffer, frameDataSlot.slot,
                                    bitstreamData,
                                    decodeFrameInfo);
    }

    m_vkDevCtx->CmdBeginVideoCodingKHR(frameDataSlot.commandBuffer, &decodeBeginInfo);

    if (m_resetDecoder != false) {
        VkVideoCodingControlInfoKHR codingControlInfo = { VK_STRUCTURE_TYPE_VIDEO_CODING_CONTROL_INFO_KHR,
                                                          nullptr,
                                                          VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR };

        // Video spec requires mandatory codec reset before the first frame.
        m_vkDevCtx->CmdControlVideoCodingKHR(frameDataSlot.commandBuffer, &codingControlInfo);
        // Done with the reset
        m_resetDecoder = false;
    }

    // The references this picture reads, and a setup picture it overwrites, were written or read by
    // earlier decodes on this queue. A reference already in the DPB layout has no image barrier above,
    // so a memory barrier orders every earlier decode's access before this decode.
    const VkMemoryBarrier2KHR decodeToDecodeBarrier = {
        VK_STRUCTURE_TYPE_MEMORY_BARRIER_2_KHR,
        nullptr,
        VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
        VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR,
        VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
        VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR,
    };

    const VkDependencyInfoKHR dependencyInfo = {
        VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR,
        nullptr,
        VK_DEPENDENCY_BY_REGION_BIT,
        1,
        &decodeToDecodeBarrier,
        1,
        &bitstreamBufferMemoryBarrier,
        numDpbBarriers,
        imageBarriers,
    };
    m_vkDevCtx->CmdPipelineBarrier2KHR(frameDataSlot.commandBuffer, &dependencyInfo);

#ifdef VK_KHR_video_maintenance1
    VkVideoInlineQueryInfoKHR inlineQueryInfo { VK_STRUCTURE_TYPE_VIDEO_INLINE_QUERY_INFO_KHR,
                                                nullptr,
                                                frameSynchronizationInfo.queryPool,
                                                frameSynchronizationInfo.startQueryId,
                                                frameSynchronizationInfo.numQueries };
#endif // VK_KHR_video_maintenance1

    if (frameSynchronizationInfo.queryPool != VK_NULL_HANDLE) {

#ifdef VK_KHR_video_maintenance1
        if (m_videoMaintenance1FeaturesSupported == 1) {
            inlineQueryInfo.pNext = decodeFrameInfo.pNext;
            decodeFrameInfo.pNext = &inlineQueryInfo;
        } else
#endif // VK_KHR_video_maintenance1
        {
            m_vkDevCtx->CmdBeginQuery(frameDataSlot.commandBuffer, frameSynchronizationInfo.queryPool,
                                      frameSynchronizationInfo.startQueryId, VkQueryControlFlags());
        }
    }

    m_vkDevCtx->CmdDecodeVideoKHR(frameDataSlot.commandBuffer, &decodeFrameInfo);

    if ((frameSynchronizationInfo.queryPool != VK_NULL_HANDLE) && (m_videoMaintenance1FeaturesSupported == 0)) {
        m_vkDevCtx->CmdEndQuery(frameDataSlot.commandBuffer, frameSynchronizationInfo.queryPool,
                                frameSynchronizationInfo.startQueryId);
    }

    VkVideoEndCodingInfoKHR decodeEndInfo = { VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR };
    m_vkDevCtx->CmdEndVideoCodingKHR(frameDataSlot.commandBuffer, &decodeEndInfo);

    // In a surface mode, the frame buffer's image the picture is copied into, which the linear output
    // copy then reads as it reads a decoded picture in the frame-buffer mode.
    VkVideoPictureResourceInfoKHR frameBufferResource = {VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR};
    VulkanVideoFrameBuffer::PictureResourceInfo frameBufferInfo = VulkanVideoFrameBuffer::PictureResourceInfo();
    VkImageLayout frameBufferLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
    // The copies after the decode: in a surface mode, the context DPB's picture into its surface (the
    // copy mode) and the shown surface into the frame buffer; then the linear output. They go into the
    // decode command buffer, or into the copy family's after the decode (m_copyOnSeparateQueue).
    const VkExtent2D pictureExtent = decodeFrameInfo.dstPictureResource.codedExtent;
    const bool copyContextDpb =
        surfaceMode && m_contextDpb && !surfaceDistinctOutput && (decodePictureInfo.flags.applyFilmGrain == VK_FALSE);
    // A picture decoded into the context DPB goes to its target surface, which is left in the DPB
    // layout where it has DPB usage and in the decode output layout where it has not.
    const VkImageLayout contextDpbTargetLayout =
        (copyContextDpb && ((surfaceJob.target->usage & VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR) != 0))
            ? VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR
            : VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR;
    const VkImageLayout contextDpbTargetOldLayout = copyContextDpb ? surfaceJob.target->Layout() : VK_IMAGE_LAYOUT_UNDEFINED;
    if (copyContextDpb) {
        surfaceJob.target->SetLayout(contextDpbTargetLayout);
    }
    // The picture shown goes to the frame buffer's image of its index, which the display path and
    // the frame output read, in the layout they expect it in.
    const bool copyToFrameBuffer = surfaceMode && !contextMode;
    std::shared_ptr<vk::video::dec::DecodeSurface> shown;
    VkImageLayout shownLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkImageLayout frameBufferOldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (copyToFrameBuffer) {
        shown = surfaceJob.output ? surfaceJob.output : surfaceJob.target;
        shownLayout = shown->Layout();
        const bool frameBufferCoincide = (m_dpbAndOutputCoincide == VK_TRUE) && (decodePictureInfo.flags.applyFilmGrain == VK_FALSE);
        const uint8_t frameBufferImageType = frameBufferCoincide ? m_imageSpecsIndex.decodeDpb : m_imageSpecsIndex.decodeOut;
        frameBufferLayout = frameBufferCoincide ? VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR : VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR;
        if (m_videoFrameBuffer->GetCurrentImageResourceByIndex(currPicIdx, frameBufferImageType, &frameBufferResource,
                                                               &frameBufferInfo, frameBufferLayout) != currPicIdx) {
            LOG_ERROR("SubmitPicture(): no frame buffer image for picture %d\n", currPicIdx);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        frameBufferOldLayout = frameBufferInfo.currentImageLayout;
        frameBufferResource.codedExtent = pictureExtent;
        frameBufferInfo.currentImageLayout = frameBufferLayout;
    }
    const auto recordCopies = [&](VkCommandBuffer commandBuffer, bool onCopyFamily) {
        if (copyContextDpb) {
            RecordPictureCopy(commandBuffer, m_contextDpbImage->GetImage(), static_cast<uint32_t>(setupSlotIndex),
                              VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR, surfaceJob.target->image->GetImage(), surfaceJob.target->arrayLayer,
                              contextDpbTargetOldLayout, contextDpbTargetLayout, m_surfaceFormat, pictureExtent, onCopyFamily);
        }
        if (copyToFrameBuffer) {
            RecordPictureCopy(commandBuffer, shown->image->GetImage(), shown->arrayLayer, shownLayout, frameBufferInfo.image,
                              frameBufferInfo.baseArrayLayer, frameBufferOldLayout, frameBufferLayout, m_surfaceFormat, pictureExtent,
                              onCopyFamily);
        }
        if (m_useTransferOperation == VK_TRUE) {
            assert((pOutputPictureResource != nullptr) && (pOutputPictureResourceInfo != nullptr));
            // A surface can be smaller than the sequence's pictures, which the copy reads up to the
            // display area: it reads the frame buffer's image of the picture instead.
            CopyOptimalToLinearImage(commandBuffer,
                                     surfaceMode ? frameBufferResource : *pOutputPictureResource,
                                     surfaceMode ? frameBufferInfo : *pOutputPictureResourceInfo,
                                     surfaceMode ? frameBufferLayout
                                                 : (useSeparateDecodeOutput ? VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR
                                                                            : VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR),
                                     *pFrameFilterOutResource,
                                     *pFrameFilterOutResourceInfo,
                                     &frameSynchronizationInfo);
        }
    };
    if (!m_copyOnSeparateQueue) {
        recordCopies(frameDataSlot.commandBuffer, false);
    }

    m_vkDevCtx->EndCommandBuffer(frameDataSlot.commandBuffer);

    if (m_enableDecodeComputeFilter) {

        assert(filterCmdBuffer != nullptr);

        // When the compute filter is enabled, the decoder does NOT signal any fence.
        // The filter will signal the FB's frameCompleteFence instead.
        // The decode→filter synchronization is handled by the TL semaphore
        // (decodeCompleteTimelineValue), not a fence.
        // The filter's built-in pool node fence (filterCmdBuffer->GetFence()) is
        // NOT used by the decoder — it is only used by the encoder's
        // SyncHostOnCmdBuffComplete().
        videoDecodeCompleteFence = VK_NULL_HANDLE;
    }

    if (m_copyOnSeparateQueue) {
        // The copy after the decode signals the frame-complete fence and timeline.
        videoDecodeCompleteFence = VK_NULL_HANDLE;
    }

    // Three of the decode's own, the last copy on the copy family, and one per surface it uses whose
    // last access another user recorded.
    const uint32_t waitSemaphoreMaxCount = 3 + 1 + vk::video::dec::MaxBoundSlots + 2;
    VkSemaphoreSubmitInfoKHR waitSemaphoreInfos[waitSemaphoreMaxCount]{};

    const uint32_t signalSemaphoreMaxCount = 3;
    VkSemaphoreSubmitInfoKHR signalSemaphoreInfos[signalSemaphoreMaxCount]{};

    uint32_t waitSemaphoreCount = 0;
    uint32_t signalSemaphoreCount = 0;

    if (consumerCompleteSemaphore != VK_NULL_HANDLE) {

        waitSemaphoreInfos[waitSemaphoreCount].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR;
        waitSemaphoreInfos[waitSemaphoreCount].pNext = nullptr;
        waitSemaphoreInfos[waitSemaphoreCount].semaphore = consumerCompleteSemaphore;
        waitSemaphoreInfos[waitSemaphoreCount].value = frameSynchronizationInfo.frameConsumerDoneTimelineValue;
        waitSemaphoreInfos[waitSemaphoreCount].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        waitSemaphoreInfos[waitSemaphoreCount].deviceIndex = 0;
        waitSemaphoreCount++;
    }

    if (m_enableDecodeComputeFilter && filterCmdBuffer) {
        // When the compute filter is enabled, use the pool node's BINARY semaphore
        // for decode→filter synchronization instead of the shared TL semaphore.
        // This prevents TL backward signals: the decoder can run ahead of the filter,
        // pushing the shared TL past the filter's next signal value. With a binary
        // semaphore, each decode/filter pair has its own signal/wait — no ordering
        // conflict. The filter will be the only one signaling the TL semaphore.
        VkSemaphore decodeToFilterSemaphore = filterCmdBuffer->GetSemaphore();
        if (decodeToFilterSemaphore != VK_NULL_HANDLE) {
            signalSemaphoreInfos[signalSemaphoreCount].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR;
            signalSemaphoreInfos[signalSemaphoreCount].pNext = nullptr;
            signalSemaphoreInfos[signalSemaphoreCount].semaphore = decodeToFilterSemaphore;
            signalSemaphoreInfos[signalSemaphoreCount].value = 0; // binary semaphore
            signalSemaphoreInfos[signalSemaphoreCount].stageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
            signalSemaphoreInfos[signalSemaphoreCount].deviceIndex = 0;
            signalSemaphoreCount++;
        }
    } else if (m_copyOnSeparateQueue) {
        // The copy on the copy family waits for this value, and signals the frame-complete timeline. Both
        // signals cover all commands, the decode's result-status query among them: no pipeline stage has it.
        signalSemaphoreInfos[signalSemaphoreCount].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR;
        signalSemaphoreInfos[signalSemaphoreCount].pNext = nullptr;
        signalSemaphoreInfos[signalSemaphoreCount].semaphore = m_decodeToCopySemaphore;
        signalSemaphoreInfos[signalSemaphoreCount].value = m_decodeToCopyValue + 1;
        signalSemaphoreInfos[signalSemaphoreCount].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
        signalSemaphoreInfos[signalSemaphoreCount].deviceIndex = 0;
        signalSemaphoreCount++;
    } else if (videoDecodeCompleteSemaphore != VK_NULL_HANDLE) {
        // Without filter: signal the TL semaphore directly from the decoder.
        // The decoder is the only signaler, so TL values are monotonically increasing.
        // All commands: a surface's status is read after this signal, and the end of a result-status query
        // belongs to no pipeline stage.
        signalSemaphoreInfos[signalSemaphoreCount].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR;
        signalSemaphoreInfos[signalSemaphoreCount].pNext = nullptr;
        signalSemaphoreInfos[signalSemaphoreCount].semaphore = videoDecodeCompleteSemaphore;
        signalSemaphoreInfos[signalSemaphoreCount].value = frameSynchronizationInfo.decodeCompleteTimelineValue;
        signalSemaphoreInfos[signalSemaphoreCount].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
        signalSemaphoreInfos[signalSemaphoreCount].deviceIndex = 0;
        signalSemaphoreCount++;
    }

    if (m_hwLoadBalancingTimelineSemaphore != VK_NULL_HANDLE) {

        if (m_dumpDecodeData) {
            uint64_t  currSemValue = 0;
            VkResult semResult = m_vkDevCtx->GetSemaphoreCounterValue(*m_vkDevCtx, m_hwLoadBalancingTimelineSemaphore, &currSemValue);
            LOG_S_INFO << "\t TL semaphore value: " << currSemValue << ", status: " << semResult << std::endl;
        }

        waitSemaphoreInfos[waitSemaphoreCount].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR;
        waitSemaphoreInfos[waitSemaphoreCount].pNext = nullptr;
        waitSemaphoreInfos[waitSemaphoreCount].semaphore = m_hwLoadBalancingTimelineSemaphore;
        waitSemaphoreInfos[waitSemaphoreCount].value = m_decodePicCount; // wait for the current value to be signaled
        waitSemaphoreInfos[waitSemaphoreCount].stageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
        waitSemaphoreInfos[waitSemaphoreCount].deviceIndex = 0;
        waitSemaphoreCount++;

        signalSemaphoreInfos[signalSemaphoreCount].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR;
        signalSemaphoreInfos[signalSemaphoreCount].pNext = nullptr;
        signalSemaphoreInfos[signalSemaphoreCount].semaphore = m_hwLoadBalancingTimelineSemaphore;
        signalSemaphoreInfos[signalSemaphoreCount].value = m_decodePicCount + 1; // signal the future m_decodePicCount value
        signalSemaphoreInfos[signalSemaphoreCount].stageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
        signalSemaphoreInfos[signalSemaphoreCount].deviceIndex = 0;
        signalSemaphoreCount++;
    }

    assert(waitSemaphoreCount <= waitSemaphoreMaxCount);
    assert(signalSemaphoreCount <= signalSemaphoreMaxCount);

    VkCommandBufferSubmitInfoKHR cmdBufferInfos;
    cmdBufferInfos.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO_KHR;
    cmdBufferInfos.pNext = nullptr;
    cmdBufferInfos.commandBuffer = frameDataSlot.commandBuffer;
    cmdBufferInfos.deviceMask = 0;

    // Submit info
    VkSubmitInfo2KHR submitInfo { VK_STRUCTURE_TYPE_SUBMIT_INFO_2_KHR, nullptr };
    submitInfo.flags = 0;
    // The accesses of other users (an encode, a copy, an upload; SetSurfaceAccess) on other timelines
    // that the decode conflicts with, waited for on the GPU. The target, the output and a reference
    // the decode moves to the DPB layout are written: the decode waits for their last write and every
    // read since. A reference already in that layout is read: the decode waits for its last write
    // only, and runs beside the other readers. With a context DPB the references are the DPB's own
    // layers, not the surfaces.
    if (surfaceMode) {
        using vk::video::dec::SurfaceAccessKind;
        std::vector<std::pair<std::shared_ptr<vk::video::dec::DecodeSurface>, SurfaceAccessKind>> used;
        const auto use = [&used](const std::shared_ptr<vk::video::dec::DecodeSurface>& surface, SurfaceAccessKind kind) {
            if (!surface) {
                return;
            }
            for (auto& entry : used) {
                if (entry.first == surface) {
                    entry.second = (kind == SurfaceAccessKind::Write) ? kind : entry.second;
                    return;
                }
            }
            used.emplace_back(surface, kind);
        };
        use(surfaceJob.target, SurfaceAccessKind::Write);
        use(surfaceJob.output, SurfaceAccessKind::Write);
        for (const std::shared_ptr<vk::video::dec::DecodeSurface>& surface : surfaceJob.transitioned) {
            use(surface, SurfaceAccessKind::Write);
        }
        if (!m_contextDpb) {
            for (const std::shared_ptr<vk::video::dec::DecodeSurface>& surface : surfaceJob.references) {
                use(surface, SurfaceAccessKind::Read);
            }
        }
        for (const auto& entry : used) {
            for (const vk::video::dec::SurfaceWait& access : entry.first->Waits(entry.second, nullptr)) {
                const VkSemaphore semaphore = access.timeline->Semaphore();
                if (semaphore == videoDecodeCompleteSemaphore) {
                    continue;
                }
                uint32_t w = 0;
                while ((w < waitSemaphoreCount) && (waitSemaphoreInfos[w].semaphore != semaphore)) {
                    w++;
                }
                if (w == waitSemaphoreCount) {
                    if (waitSemaphoreCount == waitSemaphoreMaxCount) {
                        LOG_ERROR("SubmitPicture(): too many timelines to wait for\n");
                        return VK_ERROR_TOO_MANY_OBJECTS;
                    }
                    waitSemaphoreInfos[w] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
                    waitSemaphoreInfos[w].semaphore = semaphore;
                    waitSemaphoreInfos[w].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                    waitSemaphoreCount++;
                    surfaceJob.waited.push_back(access.timeline);
                }
                waitSemaphoreInfos[w].value = std::max(waitSemaphoreInfos[w].value, access.value);
            }
        }
    }
    // The copy of the previous picture on the copy family gives its source back to the decode layout:
    // wait until it has completed before decoding.
    if (m_copyOnSeparateQueue && (m_lastCopyCompleteTimelineValue > 0) &&
        (videoDecodeCompleteSemaphore != VK_NULL_HANDLE) && (waitSemaphoreCount < waitSemaphoreMaxCount)) {
        waitSemaphoreInfos[waitSemaphoreCount].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR;
        waitSemaphoreInfos[waitSemaphoreCount].pNext = nullptr;
        waitSemaphoreInfos[waitSemaphoreCount].semaphore = videoDecodeCompleteSemaphore;
        waitSemaphoreInfos[waitSemaphoreCount].value = m_lastCopyCompleteTimelineValue;
        waitSemaphoreInfos[waitSemaphoreCount].stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        waitSemaphoreInfos[waitSemaphoreCount].deviceIndex = 0;
        waitSemaphoreCount++;
    }

    submitInfo.waitSemaphoreInfoCount = waitSemaphoreCount;
    submitInfo.pWaitSemaphoreInfos = waitSemaphoreInfos;
    submitInfo.commandBufferInfoCount = 1;
    submitInfo.pCommandBufferInfos = &cmdBufferInfos;
    submitInfo.signalSemaphoreInfoCount = signalSemaphoreCount;
    submitInfo.pSignalSemaphoreInfos = signalSemaphoreInfos;

    if (videoDecodeCompleteFence != VK_NULL_HANDLE) {
        assert(VK_NOT_READY == m_vkDevCtx->GetFenceStatus(*m_vkDevCtx, videoDecodeCompleteFence));
    }
    VkResult result = m_vkDevCtx->MultiThreadedQueueSubmit(VulkanDeviceContext::DECODE,
                                                           m_currentVideoQueueIndx,
                                                           1,
                                                           &submitInfo,
                                                           videoDecodeCompleteFence,
                                                           "Video Decode",
                                                           picNumInDecodeOrder);
    assert(result == VK_SUCCESS);
    if (result != VK_SUCCESS) {
        // The pictures keep their last writer, and report the submit's error.
        if (surfaceMode) {
            const std::shared_ptr<vk::video::dec::DecodeJobStatus> failed = vk::video::dec::DecodeJobStatus::Failed(result);
            for (const auto* written : {&surfaceJob.target, &surfaceJob.output}) {
                if (*written) {
                    (*written)->SetStatus(failed);
                }
            }
        }
        return result;
    }

    if (h264) {
        for (uint32_t i = boundSlots.beginCodingSlotCount;
             i < decodeBeginInfo.referenceSlotCount; i++) {
            m_h264DpbPictures[beginSlots[i].slotIndex] = 0;
        }
        if (const auto* setup = decodeFrameInfo.pSetupReferenceSlot) {
            uint8_t& pictures = m_h264DpbPictures[setup->slotIndex];
            const VkParserFieldFlags& flags = decodePictureInfo.flags;
            const uint8_t picture = flags.fieldPic ? (flags.bottomField ? 2 : 1) : 4;
            const uint8_t otherField = flags.fieldPic ? (flags.bottomField ? 1 : 2) : 0;
            pictures = (pictures & otherField) | (flags.refPic ? picture : 0);
        }
    }

    if (m_copyOnSeparateQueue) {
        // The copy to the linear image, on the copy family after the decode: it signals the frame-complete
        // fence and timeline the decode signals without a copy.
        m_decodeToCopyValue++;
        if (m_copyCommandBuffers.size() <= frameDataSlot.slot) {
            const size_t first = m_copyCommandBuffers.size();
            m_copyCommandBuffers.resize(frameDataSlot.slot + 1, VK_NULL_HANDLE);
            VkCommandBufferAllocateInfo allocateInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
            allocateInfo.commandPool = m_copyCommandPool;
            allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            allocateInfo.commandBufferCount = (uint32_t)(m_copyCommandBuffers.size() - first);
            result = m_vkDevCtx->AllocateCommandBuffers(*m_vkDevCtx, &allocateInfo, &m_copyCommandBuffers[first]);
            if (result != VK_SUCCESS) {
                m_copyCommandBuffers.resize(first);
                return result;
            }
        }
        VkCommandBuffer copyCommandBuffer = m_copyCommandBuffers[frameDataSlot.slot];
        // The slot's frame-complete fence, which the copy of the slot's last picture signaled, has signaled:
        // the frame buffer waited for it before giving out the slot.
        m_vkDevCtx->ResetCommandBuffer(copyCommandBuffer, 0);
        m_vkDevCtx->BeginCommandBuffer(copyCommandBuffer, &beginInfo);
        recordCopies(copyCommandBuffer, true);
        m_vkDevCtx->EndCommandBuffer(copyCommandBuffer);

        VkSemaphoreSubmitInfoKHR copyWait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
        copyWait.semaphore = m_decodeToCopySemaphore;
        copyWait.value = m_decodeToCopyValue;
        copyWait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkSemaphoreSubmitInfoKHR copySignal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
        copySignal.semaphore = videoDecodeCompleteSemaphore;
        copySignal.value = frameSynchronizationInfo.decodeCompleteTimelineValue;
        copySignal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkCommandBufferSubmitInfoKHR copyCommandBufferInfo{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO_KHR};
        copyCommandBufferInfo.commandBuffer = copyCommandBuffer;
        VkSubmitInfo2KHR copySubmitInfo{VK_STRUCTURE_TYPE_SUBMIT_INFO_2_KHR};
        copySubmitInfo.waitSemaphoreInfoCount = 1;
        copySubmitInfo.pWaitSemaphoreInfos = &copyWait;
        copySubmitInfo.commandBufferInfoCount = 1;
        copySubmitInfo.pCommandBufferInfos = &copyCommandBufferInfo;
        copySubmitInfo.signalSemaphoreInfoCount = (videoDecodeCompleteSemaphore != VK_NULL_HANDLE) ? 1 : 0;
        copySubmitInfo.pSignalSemaphoreInfos = &copySignal;
        result = m_vkDevCtx->MultiThreadedQueueSubmit(VulkanDeviceContext::DECODE_COPY, 0, 1, &copySubmitInfo,
                                                      frameCompleteFence, "Video Decode Copy", picNumInDecodeOrder);
        assert(result == VK_SUCCESS);
        if (result != VK_SUCCESS) {
            return result;
        }
        if (videoDecodeCompleteSemaphore != VK_NULL_HANDLE) {
            m_lastCopyCompleteTimelineValue = frameSynchronizationInfo.decodeCompleteTimelineValue;
        }
    }

    if (m_dumpDecodeData) {
        LOG_S_INFO << "\t +++++++++++++++++++++++++++< " << currPicIdx << " >++++++++++++++++++++++++++++++" << std::endl;
        LOG_S_INFO << "\t => Decode Submitted for CurrPicIdx: " << currPicIdx << std::endl
                  << "\t\tm_nPicNumInDecodeOrder: " << picNumInDecodeOrder << "\t\tframeCompleteFence " << videoDecodeCompleteFence
                  << "\t\tvideoDecodeCompleteSemaphore " << videoDecodeCompleteSemaphore << "\t\tdstImageView "
                  << decodeFrameInfo.dstPictureResource.imageViewBinding << std::endl;
    }


    if (m_dumpDecodeData && (m_hwLoadBalancingTimelineSemaphore != VK_NULL_HANDLE)) { // For TL semaphore debug
       uint64_t  currSemValue = 0;
       VkResult semResult = m_vkDevCtx->GetSemaphoreCounterValue(*m_vkDevCtx, m_hwLoadBalancingTimelineSemaphore, &currSemValue);
       LOG_S_INFO << "\t TL semaphore value ater submit: " << currSemValue << ", status: " << semResult << std::endl;

       const bool waitOnTlSemaphore = false;
       if (waitOnTlSemaphore) {
           uint64_t value = m_decodePicCount + 1; // wait on the future m_decodePicCount
           VkSemaphoreWaitInfo waitInfo = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, VK_SEMAPHORE_WAIT_ANY_BIT, 1,
                                        &m_hwLoadBalancingTimelineSemaphore, &value };
           LOG_S_INFO << "\t TL semaphore wait for value: " << value << std::endl;
           semResult = m_vkDevCtx->WaitSemaphores(*m_vkDevCtx, &waitInfo, gLongTimeout);

           semResult = m_vkDevCtx->GetSemaphoreCounterValue(*m_vkDevCtx, m_hwLoadBalancingTimelineSemaphore, &currSemValue);
           LOG_S_INFO << "\t TL semaphore value: " << currSemValue << ", status: " << semResult << std::endl;
       }
    }

    // For fence/sync interlaced content.
    // Use frameCompleteFence (the FB fence) — videoDecodeCompleteFence may be NULL HANDLE.
    if (decodePictureInfo.flags.fieldPic && (frameCompleteFence != VK_NULL_HANDLE)) {
        result = m_vkDevCtx->WaitForFences(*m_vkDevCtx, 1, &frameCompleteFence, true, gFenceTimeout);
        assert(result == VK_SUCCESS);
        result = m_vkDevCtx->GetFenceStatus(*m_vkDevCtx, frameCompleteFence);
        assert(result == VK_SUCCESS);
    }

    const bool checkDecodeStatus = false; // Check the queries
    if (checkDecodeStatus && (frameSynchronizationInfo.queryPool != VK_NULL_HANDLE)) {
        VkQueryResultStatusKHR decodeStatus;
        result = m_vkDevCtx->GetQueryPoolResults(*m_vkDevCtx,
                                         frameSynchronizationInfo.queryPool,
                                         frameSynchronizationInfo.startQueryId,
                                         1,
                                         sizeof(decodeStatus),
                                         &decodeStatus,
                                         sizeof(decodeStatus),
                                         VK_QUERY_RESULT_WITH_STATUS_BIT_KHR | VK_QUERY_RESULT_WAIT_BIT);

        assert(result == VK_SUCCESS);
        assert(decodeStatus == VK_QUERY_RESULT_STATUS_COMPLETE_KHR);

        if (m_dumpDecodeData) {
            LOG_S_INFO << "\t +++++++++++++++++++++++++++< " << currPicIdx << " >++++++++++++++++++++++++++++++" << std::endl;
            LOG_S_INFO << "\t => Decode Status for CurrPicIdx: " << currPicIdx << std::endl
                      << "\t\tdecodeStatus: " << decodeStatus << std::endl;
        }
    }

    if (m_hwLoadBalancingTimelineSemaphore != VK_NULL_HANDLE) {
        m_currentVideoQueueIndx++;
        m_currentVideoQueueIndx %= m_vkDevCtx->GetVideoDecodeNumQueues();
    }

    if (m_enableDecodeComputeFilter) {

        assert(filterCmdBuffer != nullptr);

        VkSharedBaseObj<VkImageResourceView> inputImageView;
        VkSharedBaseObj<VkImageResourceView> outputImageView;
        assert(m_imageSpecsIndex.filterIn != InvalidImageTypeIdx);
        int32_t index = m_videoFrameBuffer->GetCurrentImageResourceByIndex(currPicIdx, m_imageSpecsIndex.filterIn, inputImageView);
        assert(index == currPicIdx);
        assert(inputImageView);

        if ((index != currPicIdx) || !inputImageView) {
            return VK_ERROR_UNKNOWN;
        }

        assert(m_imageSpecsIndex.filterOut != InvalidImageTypeIdx);
        index = m_videoFrameBuffer->GetCurrentImageResourceByIndex(currPicIdx, m_imageSpecsIndex.filterOut,
                                                                   outputImageView);
        assert(index == currPicIdx);

        VkVideoPictureResourceInfoKHR outputImageResource {VK_STRUCTURE_TYPE_VIDEO_PICTURE_RESOURCE_INFO_KHR};
        index = m_videoFrameBuffer->GetCurrentImageResourceByIndex(currPicIdx, m_imageSpecsIndex.filterOut,
                                                                   &outputImageResource, nullptr,
                                                                   VK_IMAGE_LAYOUT_GENERAL);

        assert(index == currPicIdx);
        outputImageResource.codedExtent = decodeFrameInfo.dstPictureResource.codedExtent;
        assert(outputImageView);
        assert(inputImageView->GetImageView() != outputImageView->GetImageView());
        assert(inputImageView->GetPlaneImageView(0) != outputImageView->GetPlaneImageView(0));
        assert(inputImageView->GetPlaneImageView(1) != outputImageView->GetPlaneImageView(1));

        assert(decodeFrameInfo.dstPictureResource.imageViewBinding == inputImageView->GetImageView());

        assert(filterCmdBuffer != nullptr);

        // Reset the filter command buffer state for new recording.
        // syncWithHost=false because the filter's pool node fence is NOT used
        // by the decoder. The pool node lifetime is protected by the shared_ptr
        // held in the frame slot's filterPoolNode — only released after
        // QueuePictureForDecode waits on frameCompleteFence (filter done).
        filterCmdBuffer->ResetCommandBuffer(false, "computeFilterCmdBuf");

        // Begin command buffer
        VkCommandBufferBeginInfo computeBeginInfo = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr };
        // beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        VkCommandBuffer cmdBuf = filterCmdBuffer->BeginCommandBufferRecording(computeBeginInfo);

        // Transition filter output image from UNDEFINED → GENERAL if needed.
        // This must be in the filter's command buffer (compute queue), not the
        // decode command buffer (decode queue).
        if (pFrameFilterOutResourceInfo &&
            pFrameFilterOutResourceInfo->currentImageLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
            VkImageMemoryBarrier2 filterOutBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            filterOutBarrier.srcStageMask = VK_PIPELINE_STAGE_2_NONE;
            filterOutBarrier.srcAccessMask = 0;
            filterOutBarrier.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            filterOutBarrier.dstAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
            filterOutBarrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            filterOutBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            filterOutBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            filterOutBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            filterOutBarrier.image = pFrameFilterOutResourceInfo->image;
            filterOutBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            filterOutBarrier.subresourceRange.baseMipLevel = pFrameFilterOutResourceInfo->baseMipLevel;
            filterOutBarrier.subresourceRange.levelCount = 1;
            filterOutBarrier.subresourceRange.baseArrayLayer = 0;
            filterOutBarrier.subresourceRange.layerCount = 1;

            VkDependencyInfo depInfo{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            depInfo.imageMemoryBarrierCount = 1;
            depInfo.pImageMemoryBarriers = &filterOutBarrier;
            m_vkDevCtx->CmdPipelineBarrier2KHR(cmdBuf, &depInfo);

            // Update the tracked layout so subsequent code sees GENERAL, not UNDEFINED.
            pFrameFilterOutResourceInfo->currentImageLayout = VK_IMAGE_LAYOUT_GENERAL;
        }

        // The filter's INPUT is the DPB layer the decode just wrote, and the compute shader
        // reads it as a storage image -- which is only defined in VK_IMAGE_LAYOUT_GENERAL.
        // Nothing else moves it out of VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR: the decoder
        // transitions a layer exactly once, from UNDEFINED, on its first use. Without this
        // transition the descriptor's declared layout does not match the image's actual
        // layout.
        //
        // Transition it here and put it back before the command buffer ends, so the decoder's
        // own layout tracking -- which still believes the layer is in VIDEO_DECODE_DPB_KHR --
        // stays true and later frames can keep referencing the layer without a transition.
        const uint32_t inLayer = inputImageView->GetImageSubresourceRange().baseArrayLayer;
        const uint32_t inLevel = inputImageView->GetImageSubresourceRange().baseMipLevel;
        const VkImage  inImage = inputImageView->GetImageResource()->GetImage();
        {
            VkImageMemoryBarrier2 inB{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            inB.srcStageMask  = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            inB.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
            inB.dstStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            inB.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
            inB.oldLayout     = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
            inB.newLayout     = VK_IMAGE_LAYOUT_GENERAL;
            inB.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            inB.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            inB.image = inImage;
            inB.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, inLevel, 1, inLayer, 1 };
            VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.imageMemoryBarrierCount = 1;
            di.pImageMemoryBarriers = &inB;
            m_vkDevCtx->CmdPipelineBarrier2KHR(cmdBuf, &di);
        }

        result = m_yuvFilter->RecordCommandBuffer(cmdBuf,
                                                  filterCmdBuffer->GetNodePoolIndex(),
                                                  inputImageView.get(),
                                                  &decodeFrameInfo.dstPictureResource,
                                                  outputImageView.get(),
                                                  &outputImageResource);

        assert(result == VK_SUCCESS);

        {
            // Put the DPB layer back the way the decoder's layout tracking believes it is,
            // or the next frame that references this slot is decoded from an image in the
            // wrong layout.
            VkImageMemoryBarrier2 outB{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            outB.srcStageMask  = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            outB.srcAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
            outB.dstStageMask  = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            outB.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
            outB.oldLayout     = VK_IMAGE_LAYOUT_GENERAL;
            outB.newLayout     = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
            outB.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            outB.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            outB.image = inImage;
            outB.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, inLevel, 1, inLayer, 1 };
            VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            di.imageMemoryBarrierCount = 1;
            di.pImageMemoryBarriers = &outB;
            m_vkDevCtx->CmdPipelineBarrier2KHR(cmdBuf, &di);
        }

        // Post-dispatch image barrier: flush compute shader writes for consumers.
        // For LINEAR output (dump path): flush to host so CPU-mapped reads see the data.
        // For OPTIMAL output (display path): make writes visible to graphics sampling.
        {
            VkImageMemoryBarrier2 imgBarrier{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
            imgBarrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            imgBarrier.srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT;
            imgBarrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
            imgBarrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
            imgBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            imgBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            imgBarrier.image = outputImageView->GetImageResource()->GetImage();
            imgBarrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            imgBarrier.subresourceRange.baseMipLevel = outputImageView->GetImageSubresourceRange().baseMipLevel;
            imgBarrier.subresourceRange.levelCount = 1;
            imgBarrier.subresourceRange.baseArrayLayer = 0;
            imgBarrier.subresourceRange.layerCount = 1;

            VkImageTiling outputTiling = outputImageView->GetImageResource()->GetImageCreateInfo().tiling;
            if (outputTiling == VK_IMAGE_TILING_LINEAR) {
                // LINEAR image: dump pool reads via CPU-mapped memory.
                // HOST_READ_BIT flushes GPU caches so host sees the writes.
                imgBarrier.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT |
                                          VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                imgBarrier.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT |
                                           VK_ACCESS_2_MEMORY_READ_BIT;
            } else {
                // OPTIMAL image: display reads via graphics sampling.
                imgBarrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
                imgBarrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT;
            }

            VkDependencyInfo depInfo{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            depInfo.imageMemoryBarrierCount = 1;
            depInfo.pImageMemoryBarriers = &imgBarrier;
            m_vkDevCtx->CmdPipelineBarrier2KHR(cmdBuf, &depInfo);
        }

        result = filterCmdBuffer->EndCommandBufferRecording(cmdBuf);
        assert(result == VK_SUCCESS);

        // Wait on the pool node's binary semaphore (signaled by decode submit).
        // Signal the TL semaphore @ filterCompleteTimelineValue.
        // The filter is now the ONLY signaler on the TL semaphore, so values
        // are monotonically increasing on the compute queue — no backward signals.
        VkSemaphore decodeToFilterSemaphore = filterCmdBuffer->GetSemaphore();
        // This submit goes to the COMPUTE queue, so the wait stage mask may only name
        // stages that queue family supports
        // (VUID-VkSemaphoreSubmitInfo-stageMask-03929). A compute family that does
        // not also carry video-decode support has no video-decode stage, so
        // VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR cannot be named here even though
        // the semaphore it waits on is signalled by the decode submit. ALL_COMMANDS
        // is legal on every queue and covers the whole command buffer -- the dispatch
        // plus the layout transition that precedes it, which is a transfer-class
        // operation -- so it does not have to be revisited as the recording grows.
        const VkPipelineStageFlags2KHR waitDecoderStageMasks = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        const uint64_t computeCompleteTimelineValue = frameSynchronizationInfo.filterCompleteTimelineValue;
        const VkPipelineStageFlags2KHR signalComputeStageMasks = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT_KHR;

        // The filter signals the FB's frameCompleteFence — this is the fence
        // that QueuePictureForDecode waits on before reusing the DPB slot.
        const uint64_t binarySemaphoreValue = 0; // binary semaphore wait value
        result = m_yuvFilter->SubmitCommandBuffer(1, // commandBufferCount
                                                  filterCmdBuffer->GetCommandBuffer(),
                                                  1, // waitSemaphoreCount
                                                  &decodeToFilterSemaphore,
                                                  &binarySemaphoreValue,
                                                  &waitDecoderStageMasks,
                                                  1, // signalSemaphoreCount
                                                  &videoDecodeCompleteSemaphore,
                                                  &computeCompleteTimelineValue,
                                                  &signalComputeStageMasks,
                                                  frameCompleteFence);
        assert(result == VK_SUCCESS);
        filterCmdBuffer->SetCommandBufferSubmitted();
        bool syncCpuAfterStaging = false;
        if (syncCpuAfterStaging) {
            // Wait on frameCompleteFence (signaled by filter submit, not decode submit)
            if (frameCompleteFence != VkFence()) {
                result = m_vkDevCtx->WaitForFences(*m_vkDevCtx, 1, &frameCompleteFence, true, gFenceTimeout);
                if (result != VK_SUCCESS) {
                    uint64_t currentTL = 0;
                    m_vkDevCtx->GetSemaphoreCounterValue(*m_vkDevCtx, videoDecodeCompleteSemaphore, &currentTL);
                    LOG_ERROR("[SYNC-FAIL] Filter fence timeout! pic=%d, result=%d, "
                            "TL current=%llu, filterTL=%llu, decodeTL=%llu, "
                            "binarySem=%p\n",
                            currPicIdx, result,
                            (unsigned long long)currentTL,
                            (unsigned long long)computeCompleteTimelineValue,
                            (unsigned long long)frameSynchronizationInfo.decodeCompleteTimelineValue,
                            (void*)decodeToFilterSemaphore);
                }
                assert(result == VK_SUCCESS);
            }
            // Also wait on the filter TL semaphore value
            if (videoDecodeCompleteSemaphore != VkSemaphore()) {
                VkSemaphoreWaitInfo waitInfo = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                                                  nullptr, 0, 1,
                                                  &videoDecodeCompleteSemaphore,
                                                  &computeCompleteTimelineValue };
                result = m_vkDevCtx->WaitSemaphores(*m_vkDevCtx, &waitInfo, gFenceTimeout);
                assert(result == VK_SUCCESS);
                uint64_t currentValue = 0;
                m_vkDevCtx->GetSemaphoreCounterValue(*m_vkDevCtx, videoDecodeCompleteSemaphore, &currentValue);
                LOG_INFO("[SYNC] Filter TL semaphore OK (pic=%d, expected=%llu, current=%llu)\n",
                        currPicIdx, (unsigned long long)computeCompleteTimelineValue,
                        (unsigned long long)currentValue);
            }
        }
    }

    // Sync debug: CPU wait after ALL stages (decode + filter if enabled).
    // This serializes the pipeline — every frame completes before the next starts.
    const bool checkIdleSync = false; // For fence/sync/idle debugging
    if (checkIdleSync) {
        // Wait on frameCompleteFence — signaled by the last producer
        // (decoder without filter, filter with filter enabled)
        if (frameCompleteFence != VkFence()) {
            vk::WaitAndResetFence(m_vkDevCtx, *m_vkDevCtx, frameCompleteFence,
                                  false, "frameProducerStallDoneFence");
        }
        // Wait on the TL semaphore for the last stage
        if (videoDecodeCompleteSemaphore != VkSemaphore()) {
            uint64_t waitValue = m_enableDecodeComputeFilter
                ? frameSynchronizationInfo.filterCompleteTimelineValue
                : frameSynchronizationInfo.decodeCompleteTimelineValue;
            VkSemaphoreWaitInfo waitInfo = { VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO,
                                              nullptr, 0, 1,
                                              &videoDecodeCompleteSemaphore, &waitValue };
            result = m_vkDevCtx->WaitSemaphores(*m_vkDevCtx, &waitInfo, gFenceTimeout);
            assert(result == VK_SUCCESS);
        }
    }

    m_decodePicCount++;

    m_lastCompleteSemaphore = videoDecodeCompleteSemaphore;
    m_lastCompleteTimelineValue = m_enableDecodeComputeFilter ? frameSynchronizationInfo.filterCompleteTimelineValue
                                                              : frameSynchronizationInfo.decodeCompleteTimelineValue;
    if (surfaceMode) {
        // The decode's status, read from its query slot once the decode is complete. The second field
        // of a frame keeps the status of the first, which wrote the same surface.
        vk::video::dec::DecodeJobStatus::QueryReader reader;
        if ((frameSynchronizationInfo.queryPool != VK_NULL_HANDLE) && (frameSynchronizationInfo.numQueries > 0)) {
            const VulkanDeviceContext* vkDevCtx = m_vkDevCtx;
            const VkQueryPool queryPool = frameSynchronizationInfo.queryPool;
            const uint32_t query = frameSynchronizationInfo.startQueryId;
            reader = [vkDevCtx, queryPool, query](VkQueryResultStatusKHR* pStatus) {
                return vkDevCtx->GetQueryPoolResults(*vkDevCtx, queryPool, query, 1, sizeof(*pStatus), pStatus, sizeof(*pStatus),
                                                     VK_QUERY_RESULT_WITH_STATUS_BIT_KHR);
            };
        }
        const bool secondField = (packet.picture.flags.fieldPic != 0) && (packet.picture.flags.secondField != 0);
        std::shared_ptr<vk::video::dec::DecodeJobStatus> firstField;
        if (secondField && surfaceJob.target) {
            firstField = surfaceJob.target->Writer().status;
        }
        surfaceJob.status = std::make_shared<vk::video::dec::DecodeJobStatus>(std::move(reader), std::move(firstField));
        surfaceJob.completeSemaphore = m_lastCompleteSemaphore;
        surfaceJob.completeValue = m_lastCompleteTimelineValue;
        // The surfaces hold the semaphore's owner: the context's timeline, or the frame buffer whose
        // semaphore the decode signals.
        vk::video::dec::SurfaceWriter writer;
        writer.timeline = OwnTimeline();
        writer.value = m_lastCompleteTimelineValue;
        writer.status = surfaceJob.status;
        for (const auto* written : {&surfaceJob.target, &surfaceJob.output}) {
            if (*written) {
                (*written)->SetWriter(writer);
                (*written)->codedExtent = decodeFrameInfo.dstPictureResource.codedExtent;
            }
        }
        // A reference the decode moved to the DPB layout is written, its decode status kept; the
        // others are read.
        if (!m_contextDpb) {
            for (const std::shared_ptr<vk::video::dec::DecodeSurface>& reference : surfaceJob.references) {
                if ((reference == surfaceJob.target) || (reference == surfaceJob.output)) {
                    continue;
                }
                const bool moved = std::find(surfaceJob.transitioned.begin(), surfaceJob.transitioned.end(), reference) !=
                                   surfaceJob.transitioned.end();
                if (moved) {
                    reference->SetAccess(vk::video::dec::SurfaceAccessKind::Write, VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR,
                                         writer.timeline, writer.value);
                } else {
                    reference->AddRead(writer.timeline, writer.value);
                }
            }
        }
        // The job's surfaces live until the next decode of the frame buffer index or of the job, which
        // waits for this one.
        if (static_cast<size_t>(currPicIdx) >= m_jobSurfaces.size()) {
            m_jobSurfaces.resize(currPicIdx + 1);
        }
        m_jobSurfaces[currPicIdx] = std::move(surfaceJob);
    }
    if (pResult != nullptr) {
        pResult->target = surfaceMode ? surfacePacket.picture.target : packet.picture.target;
        pResult->output = surfaceMode ? surfacePacket.picture.output : vk::video::dec::NoSurface;
        pResult->completeTimelineValue = m_lastCompleteTimelineValue;
    }
    return VK_SUCCESS;
}

VkResult VkVideoDecoder::Configure(const vk::video::dec::DecodeFormat& format, vk::video::dec::ConfigureResult* pResult)
{
    VkParserDetectedVideoFormat videoFormat = {};
    videoFormat.codec = format.codec;
    videoFormat.codecProfile = format.codecProfile;
    videoFormat.chromaSubsampling = format.chromaSubsampling;
    videoFormat.lumaBitDepth = format.lumaBitDepth;
    videoFormat.chromaBitDepth = format.chromaBitDepth;
    // The bit depth a flag names, or the number for a depth no flag names.
    const auto bitDepthMinus8 = [](VkVideoComponentBitDepthFlagsKHR depth, uint8_t minus8) -> uint8_t {
        switch (depth) {
            case VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR:
                return 0;
            case VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR:
                return 2;
            case VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR:
                return 4;
            default:
                return minus8;
        }
    };
    videoFormat.bit_depth_luma_minus8 = bitDepthMinus8(format.lumaBitDepth, format.lumaBitDepthMinus8);
    videoFormat.bit_depth_chroma_minus8 = bitDepthMinus8(format.chromaBitDepth, format.chromaBitDepthMinus8);
    videoFormat.canUseFields = format.interlaced ? 1 : 0;
    videoFormat.filmGrainUsed = format.filmGrain ? 1 : 0;
    videoFormat.coded_width = format.codedExtent.width;
    videoFormat.coded_height = format.codedExtent.height;
    videoFormat.display_area.left = format.displayArea.offset.x;
    videoFormat.display_area.top = format.displayArea.offset.y;
    videoFormat.display_area.right = format.displayArea.offset.x + static_cast<int32_t>(format.displayArea.extent.width);
    videoFormat.display_area.bottom = format.displayArea.offset.y + static_cast<int32_t>(format.displayArea.extent.height);
    videoFormat.max_session_width = format.maxCodedExtent.width;
    videoFormat.max_session_height = format.maxCodedExtent.height;
    videoFormat.minNumDecodeSurfaces = format.minPictureCount;
    videoFormat.maxNumDpbSlots = format.dpbSlotCount;
    videoFormat.progressive_sequence = format.progressive ? 1 : 0;
    videoFormat.frame_rate.numerator = format.frameRateNumerator;
    videoFormat.frame_rate.denominator = format.frameRateDenominator;
    videoFormat.video_signal_description.video_format = format.videoFormat;
    videoFormat.video_signal_description.video_full_range_flag = format.videoFullRange ? 1 : 0;
    videoFormat.video_signal_description.color_primaries = format.colorPrimaries;
    videoFormat.video_signal_description.transfer_characteristics = format.transferCharacteristics;
    videoFormat.video_signal_description.matrix_coefficients = format.matrixCoefficients;
    videoFormat.sequenceUpdate = format.sequenceUpdate ? 1 : 0;

    const VulkanVideoSession* const previousSession = m_videoSession.get();
    const int32_t pictureCount = StartVideoSequence(&videoFormat);
    if (pictureCount < 0) {
        return (m_videoSequenceResult != VK_SUCCESS) ? m_videoSequenceResult : VK_ERROR_INITIALIZATION_FAILED;
    }
    if (pResult != nullptr) {
        pResult->pictureCount = static_cast<uint32_t>(pictureCount);
        pResult->sessionRecreated = (m_videoSession.get() != previousSession);
        if (m_videoSession) {
            pResult->sessionMaxCodedExtent = m_videoSession->GetMaxCodedExtent();
            pResult->sessionMaxDpbSlots = m_videoSession->GetMaxDpbSlots();
        }
    }
    return VK_SUCCESS;
}

VkResult VkVideoDecoder::ReleaseSurface(vk::video::dec::SurfaceId id)
{
    // An implicit surface stays with its producer id, which the producer gives a later picture: the
    // context keeps it for that picture, and the device frees its image once the context is gone
    // and no job or slot holds it. The pictures of a context made on a frame buffer are the frame
    // buffer's, and a producer's own surfaces are the producer's to destroy.
    if ((m_surfaceMode == SurfaceMode::Context) && m_contextImplicitSurfaces) {
        return (m_producerSurfaces.count(id) != 0) ? VK_SUCCESS : VK_ERROR_UNKNOWN;
    }
    return VK_ERROR_FEATURE_NOT_PRESENT;
}

VkResult VkVideoDecoder::Flush()
{
    if ((m_lastCompleteSemaphore == VK_NULL_HANDLE) || (m_lastCompleteTimelineValue == 0)) {
        return VK_SUCCESS;
    }
    const VkSemaphoreWaitInfo waitInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &m_lastCompleteSemaphore,
                                          &m_lastCompleteTimelineValue};
    return m_vkDevCtx->WaitSemaphores(*m_vkDevCtx, &waitInfo, gLongTimeout);
}

VkDeviceSize VkVideoDecoder::GetBitstreamBuffer(VkDeviceSize size,
                                                VkDeviceSize minBitstreamBufferOffsetAlignment,
                                                VkDeviceSize minBitstreamBufferSizeAlignment,
                                                const uint8_t* pInitializeBufferMemory,
                                                VkDeviceSize initializeBufferMemorySize,
                                                VkSharedBaseObj<VulkanBitstreamBuffer>& bitstreamBuffer)
{
    assert(initializeBufferMemorySize <= size);
    // size_t newSize = 4 * 1024 * 1024;
    VkDeviceSize newSize = size;
    assert(m_vkDevCtx);

    VkSharedBaseObj<VulkanBitstreamBufferImpl> newBitstreamBuffer;

    const bool enablePool = true;
    const bool debugBitstreamBufferDumpAlloc = false;
    int32_t availablePoolNode = -1;
    if (enablePool) {
        availablePoolNode = m_decodeFramesData.GetBitstreamBuffersQueue().GetAvailableNodeFromPool(newBitstreamBuffer);
    }
    if (!(availablePoolNode >= 0)) {
        VkResult result = VulkanBitstreamBufferImpl::Create(m_vkDevCtx,
                m_vkDevCtx->GetVideoDecodeQueueFamilyIdx(),
                VK_BUFFER_USAGE_VIDEO_DECODE_SRC_BIT_KHR |
                    (m_syncTestBitstreamCopy ? VK_BUFFER_USAGE_TRANSFER_SRC_BIT : 0),
                newSize, minBitstreamBufferOffsetAlignment,
                minBitstreamBufferSizeAlignment,
                pInitializeBufferMemory, initializeBufferMemorySize, newBitstreamBuffer);
        assert(result == VK_SUCCESS);
        if (result != VK_SUCCESS) {
            LOG_ERROR("VulkanBitstreamBufferImpl::Create() result: 0x%x\n", result);
            return 0;
        }
        if (debugBitstreamBufferDumpAlloc) {
            LOG_S_INFO << "\tAllocated bitstream buffer with size " << newSize << " B, " <<
                             newSize/1024 << " KB, " << newSize/1024/1024 << " MB" << std::endl;
        }
        if (enablePool) {
            int32_t nodeAddedWithIndex = m_decodeFramesData.GetBitstreamBuffersQueue().AddNodeToPool(newBitstreamBuffer, true);
            if (nodeAddedWithIndex < 0) {
                assert(!"Could not add the new node to the pool");
            }
        }

    } else {

        assert(newBitstreamBuffer);
        // A buffer from the pool has the size of the request it was made for. A larger request, such as for
        // a picture with more tiles than any before, grows it to the size asked for: the AV1 parser drops a
        // picture whose data does not fit its buffer, and the data the H.264 and H.265 parsers copy into the
        // new buffer would be cut short. A buffer in the pool is in no decode.
        if ((newBitstreamBuffer->GetMaxSize() < size) && (newBitstreamBuffer->Resize(size) < size)) {
            LOG_ERROR("VulkanBitstreamBuffer::Resize() to %llu bytes failed\n", (unsigned long long)size);
            return 0;
        }
        newSize = newBitstreamBuffer->GetMaxSize();
        assert(initializeBufferMemorySize <= newSize);

        VkDeviceSize copySize = std::min<VkDeviceSize>(initializeBufferMemorySize, newSize);
        newBitstreamBuffer->CopyDataFromBuffer((const uint8_t*)pInitializeBufferMemory,
                                               0, // srcOffset
                                               0, // dstOffset
                                               copySize);

#ifdef CLEAR_BITSTREAM_BUFFERS_ON_CREATE
        newBitstreamBuffer->MemsetData(0x0, copySize, newSize - copySize);
#endif
        if (debugBitstreamBufferDumpAlloc) {
            LOG_S_INFO << "\t\tFrom bitstream buffer pool with size " << newSize << " B, " <<
                             newSize/1024 << " KB, " << newSize/1024/1024 << " MB" << std::endl;

            LOG_S_INFO << "\t\t\t FreeNodes " << m_decodeFramesData.GetBitstreamBuffersQueue().GetFreeNodesNumber();
            LOG_S_INFO << " of MaxNodes " << m_decodeFramesData.GetBitstreamBuffersQueue().GetMaxNodes();
            LOG_S_INFO << ", AvailableNodes " << m_decodeFramesData.GetBitstreamBuffersQueue().GetAvailableNodesNumber();
            LOG_S_INFO << std::endl;
        }
    }
    bitstreamBuffer = newBitstreamBuffer;
    if (newSize > m_maxStreamBufferSize) {
        LOG_S_INFO << "\nRe-allocated bitstream buffer with size " << newSize << " B, " <<
                             newSize/1024 << " KB, " << newSize/1024/1024 << " MB" << std::endl;
        LOG_S_INFO << "Previously set max bitstream buffer size was " << m_maxStreamBufferSize << " B, " <<
                m_maxStreamBufferSize/1024 << " KB, " << m_maxStreamBufferSize/1024/1024 << " MB" << std::endl;
        m_maxStreamBufferSize = newSize;
    }
    return bitstreamBuffer->GetMaxSize();
}

VkResult VkVideoDecoder::Create(const VulkanDeviceContext* vkDevCtx,
                                VkSharedBaseObj<VulkanVideoFrameBuffer>& videoFrameBuffer,
                                int32_t videoQueueIndx,
                                uint32_t enableDecoderFeatures,
                                VulkanFilterYuvCompute::FilterType filterType,
                                int32_t numDecodeImagesInFlight,
                                int32_t,
                                int32_t numBitstreamBuffersToPreallocate,
                                VkSharedBaseObj<VkVideoDecoder>& vkVideoDecoder)
{
    VkSharedBaseObj<VkVideoDecoder> vkDecoder(new VkVideoDecoder(vkDevCtx,
                                                                 videoFrameBuffer,
                                                                 videoQueueIndx,
                                                                 enableDecoderFeatures,
                                                                 filterType,
                                                                 numDecodeImagesInFlight,
                                                                 numBitstreamBuffersToPreallocate));
    if (vkDecoder) {
        vkVideoDecoder = vkDecoder;
        return VK_SUCCESS;
    }

    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

VkResult VkVideoDecoder::CreateContext(const VkSharedBaseObj<vk::video::dec::VkVideoDecodeDevice>& decodeDevice,
                                       const vk::video::dec::DecodeContextCreateInfo& info,
                                       VkSharedBaseObj<vk::video::dec::IDecodeContext>& context)
{
    const VulkanDeviceContext* vkDevCtx = decodeDevice ? decodeDevice->GetDeviceContext() : nullptr;
    if ((vkDevCtx == nullptr) || (vkDevCtx->GetVideoDecodeQueueFamilyIdx() == -1) || (vkDevCtx->GetVideoDecodeNumQueues() == 0)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    VkSharedBaseObj<VulkanVideoFrameBuffer> noFrameBuffer;
    VkSharedBaseObj<VkVideoDecoder> decoder(new VkVideoDecoder(vkDevCtx, noFrameBuffer, info.queueIndex));
    if (!decoder) {
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    decoder->m_surfaceMode = SurfaceMode::Context;
    decoder->m_decodeDevice = decodeDevice;
    decoder->m_contextImplicitSurfaces = info.implicitSurfaces;
    decoder->m_implicitSurfaceUsage = info.implicitSurfaceUsage;
    decoder->m_jobPool.reset(new vk::video::dec::VkVideoDecodeJobPool(vkDevCtx));
    context = decoder;
    return VK_SUCCESS;
}

VkResult VkVideoDecoder::InitSeparateCopy()
{
    if (m_copyCommandPool != VK_NULL_HANDLE) {
        return VK_SUCCESS;
    }
    VkCommandPoolCreateInfo poolInfo{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = (uint32_t)m_vkDevCtx->GetVideoDecodeCopyQueueFamilyIdx();
    VkResult result = m_vkDevCtx->CreateCommandPool(*m_vkDevCtx, &poolInfo, nullptr, &m_copyCommandPool);
    if (result != VK_SUCCESS) {
        m_copyCommandPool = VK_NULL_HANDLE;
        return result;
    }
    VkSemaphoreTypeCreateInfo timelineInfo{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    timelineInfo.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    timelineInfo.initialValue = 0;
    const VkSemaphoreCreateInfo semaphoreInfo{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &timelineInfo};
    result = m_vkDevCtx->CreateSemaphore(*m_vkDevCtx, &semaphoreInfo, nullptr, &m_decodeToCopySemaphore);
    if (result != VK_SUCCESS) {
        DeinitSeparateCopy();
    }
    m_decodeToCopyValue = 0;
    return result;
}

void VkVideoDecoder::DeinitSeparateCopy()
{
    if (!m_copyCommandBuffers.empty()) {
        m_vkDevCtx->FreeCommandBuffers(*m_vkDevCtx, m_copyCommandPool, (uint32_t)m_copyCommandBuffers.size(),
                                       m_copyCommandBuffers.data());
        m_copyCommandBuffers.clear();
    }
    if (m_copyCommandPool != VK_NULL_HANDLE) {
        m_vkDevCtx->DestroyCommandPool(*m_vkDevCtx, m_copyCommandPool, nullptr);
        m_copyCommandPool = VK_NULL_HANDLE;
    }
    if (m_decodeToCopySemaphore != VK_NULL_HANDLE) {
        m_vkDevCtx->DestroySemaphore(*m_vkDevCtx, m_decodeToCopySemaphore, nullptr);
        m_decodeToCopySemaphore = VK_NULL_HANDLE;
    }
    m_lastCopyCompleteTimelineValue = 0;
}

void VkVideoDecoder::Deinitialize()
{
    if (m_vkDevCtx == nullptr) {
        return;
    }

    if (m_surfaceMode == SurfaceMode::FrameBuffer) {
        // The frame buffer's images are also read by the player's display, on other queues.
        if (*m_vkDevCtx) {
            m_vkDevCtx->DeviceWaitIdle();
        }
    } else {
        // A decode context waits for its own decodes only: other contexts on the device keep running.
        WaitOwnWork();
    }

    DeinitSeparateCopy();

    if (m_hwLoadBalancingTimelineSemaphore != VK_NULL_HANDLE) {
        m_vkDevCtx->DestroySemaphore(*m_vkDevCtx, m_hwLoadBalancingTimelineSemaphore, NULL);
        m_hwLoadBalancingTimelineSemaphore = VK_NULL_HANDLE;
    }

    if (m_dpbYcbcrConversion != VK_NULL_HANDLE) {
        m_vkDevCtx->DestroySamplerYcbcrConversion(*m_vkDevCtx, m_dpbYcbcrConversion, nullptr);
        m_dpbYcbcrConversion = VK_NULL_HANDLE;
    }

    if (m_filterOutYcbcrConversion != VK_NULL_HANDLE) {
        m_vkDevCtx->DestroySamplerYcbcrConversion(*m_vkDevCtx, m_filterOutYcbcrConversion, nullptr);
        m_filterOutYcbcrConversion = VK_NULL_HANDLE;
    }

    m_syncTestBitstreamBuffers.clear();
    // The surfaces outlive the context: their statuses are read before the query pools go.
    ReadJobStatuses();
    m_videoFrameBuffer = nullptr;
    m_jobPool.reset();
    m_jobSurfaces.clear();
    m_slotSurfaces.clear();
    m_decodeFramesData.deinit();
    if (m_currentPictureParameters) {
        m_currentPictureParameters->Reset();
        m_currentPictureParameters = nullptr;
    }
    // Those a parameter set still holds included: their session parameters go before the device.
    for (const std::weak_ptr<VkParserVideoPictureParameters>& made : m_pictureParametersObjects) {
        if (VkSharedBaseObj<VkParserVideoPictureParameters> pictureParameters = made.lock()) {
            pictureParameters->Reset();
        }
    }
    m_pictureParametersObjects.clear();
    m_pictureParametersSets.clear();
    m_videoSession = nullptr;
    m_yuvFilter = nullptr;
    m_vkDevCtx = nullptr;
    if (m_slotMap != nullptr) {
        vvsDpbMapDestroy(m_slotMap, nullptr);
        m_slotMap = nullptr;
    }
}

VkVideoDecoder::~VkVideoDecoder()
{
    Deinitialize();
    if (m_slotMap != nullptr) {
        vvsDpbMapDestroy(m_slotMap, nullptr);
        m_slotMap = nullptr;
    }
}


VkSharedBaseObj<vk::video::dec::SurfaceTimeline> VkVideoDecoder::OwnTimeline()
{
    if (m_surfaceMode == SurfaceMode::Context) {
        return m_jobPool->TimelineHolder();
    }
    if (!m_frameBufferTimeline || (m_frameBufferTimeline->Semaphore() != m_lastCompleteSemaphore)) {
        m_frameBufferTimeline = std::make_shared<vk::video::dec::BorrowedTimeline>(m_videoFrameBuffer, m_lastCompleteSemaphore);
    }
    return m_frameBufferTimeline;
}

VkResult VkVideoDecoder::WaitOwnWork()
{
    VkResult status = VK_SUCCESS;
    if (m_jobPool) {
        status = m_jobPool->WaitIdle();
    }
    // Each decode signals a higher value of the same timeline, so the last value covers every decode,
    // its picture copies and the filter after it.
    if ((m_lastCompleteSemaphore != VK_NULL_HANDLE) && (m_lastCompleteTimelineValue != 0)) {
        const VkSemaphoreWaitInfo waitInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &m_lastCompleteSemaphore,
                                              &m_lastCompleteTimelineValue};
        const VkResult result = m_vkDevCtx->WaitSemaphores(*m_vkDevCtx, &waitInfo, gOwnWorkTimeout);
        if (result != VK_SUCCESS) {
            LOG_ERROR("The context's decodes did not finish (%d)\n", (int)result);
            if (status == VK_SUCCESS) {
                status = (result == VK_TIMEOUT) ? VK_ERROR_DEVICE_LOST : result;
            }
        }
    }
    return status;
}

bool VkVideoDecoder::ReferencesStalePicture(const vk::video::dec::DecodePacket& packet, uint32_t* pStale) const
{
    if (m_staleReferences.empty()) {
        return false;
    }
    const auto stale = [&](int32_t entry) {
        if ((entry < 0) || (static_cast<uint32_t>(entry) >= packet.referenceCount)) {
            return false;
        }
        const vk::video::dec::PacketReference& reference = packet.references[entry];
        if ((reference.surface == vk::video::dec::NoSurface) || ((reference.flags & VVS_DPB_MAP_ENTRY_NON_EXISTING_BIT) != 0) ||
            (m_staleReferences.count(reference.surface) == 0)) {
            return false;
        }
        *pStale = reference.surface;
        return true;
    };
    // The references a picture decodes from: the H.265 RefPicSetStCurrBefore, StCurrAfter and LtCurr;
    // the AV1 and VP9 reference names; every H.264 reference of a picture that is neither an IDR nor
    // intra, since its slices choose among them.
    switch (m_videoFormat.codec) {
        case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
            for (uint32_t i = 0; i < STD_VIDEO_DECODE_H265_REF_PIC_SET_LIST_SIZE; i++) {
                if (stale(packet.names.h265StCurrBefore[i]) || stale(packet.names.h265StCurrAfter[i]) ||
                    stale(packet.names.h265LtCurr[i])) {
                    return true;
                }
            }
            return false;
        case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
        case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
            for (uint32_t i = 0; i < VVS_DPB_MAP_MAX_REFERENCE_NAMES; i++) {
                if (stale(packet.names.referenceNameEntries[i])) {
                    return true;
                }
            }
            return false;
        case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR: {
            const auto* pPictureInfo = static_cast<const VkVideoDecodeH264PictureInfoKHR*>(packet.pCodecPictureInfo);
            if ((pPictureInfo != nullptr) && (pPictureInfo->pStdPictureInfo != nullptr) &&
                (pPictureInfo->pStdPictureInfo->flags.IdrPicFlag || pPictureInfo->pStdPictureInfo->flags.is_intra)) {
                return false;
            }
            for (uint32_t i = 0; i < packet.referenceCount; i++) {
                if (stale(static_cast<int32_t>(i))) {
                    return true;
                }
            }
            return false;
        }
        default:
            return false;
    }
}

void VkVideoDecoder::ReadJobStatus(SurfaceJob& job)
{
    if (!job.status || job.status->IsRead()) {
        return;
    }
    if (job.completeSemaphore != VK_NULL_HANDLE) {
        const VkSemaphoreWaitInfo waitInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &job.completeSemaphore,
                                              &job.completeValue};
        const VkResult result = m_vkDevCtx->WaitSemaphores(*m_vkDevCtx, &waitInfo, gLongTimeout);
        if (result != VK_SUCCESS) {
            // The read finds no result and reports the decode as not complete.
            LOG_ERROR("A decode job did not finish before its status was read (%d)\n", (int)result);
        }
    }
    job.status->Read();
}

void VkVideoDecoder::ReadJobStatuses()
{
    for (SurfaceJob& job : m_jobSurfaces) {
        ReadJobStatus(job);
    }
}

VkResult VkVideoDecoder::SetSurfaceMode(SurfaceMode mode, bool contextDpb,
                                        const VkSharedBaseObj<vk::video::dec::VkVideoDecodeDevice>& decodeDevice)
{
    if (m_videoSession || ((mode != SurfaceMode::FrameBuffer) && !decodeDevice)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    // A surface picture goes to the display path through a copy into the frame buffer; the compute
    // filter reads the frame buffer's decode images directly, on another queue.
    if ((mode != SurfaceMode::FrameBuffer) && m_enableDecodeComputeFilter) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    m_surfaceMode = mode;
    m_forceContextDpb = contextDpb;
    m_decodeDevice = decodeDevice;
    return VK_SUCCESS;
}

VkExtent2D VkVideoDecoder::SurfaceExtent(VkExtent2D codedExtent) const
{
    VkExtent2D extent = {vk::alignedSize(codedExtent.width, std::max(m_pictureAccessGranularity.width, 1u)),
                         vk::alignedSize(codedExtent.height, std::max(m_pictureAccessGranularity.height, 1u))};
    const VkMpFormatInfo* formatInfo = YcbcrVkFormatInfo(m_surfaceFormat);
    if ((formatInfo != nullptr) && formatInfo->planesLayout.secondaryPlaneSubsampledX) {
        extent.width = vk::alignedSize(extent.width, 2u);
    }
    if ((formatInfo != nullptr) && formatInfo->planesLayout.secondaryPlaneSubsampledY) {
        extent.height = vk::alignedSize(extent.height, 2u);
    }
    return extent;
}

VkResult VkVideoDecoder::AcquireSurface(std::unordered_map<uint32_t, vk::video::dec::SurfaceId>& producerSurfaces,
                                        uint32_t producerId, VkExtent2D codedExtent, bool keepMapped,
                                        vk::video::dec::SurfaceId* pId)
{
    VkExtent2D needed = SurfaceExtent(codedExtent);
    if ((m_surfaceMode != SurfaceMode::Implicit) && (m_surfaceMode != SurfaceMode::Context)) {
        // A VA-API client makes its surfaces at the context's size.
        needed.width = std::max(needed.width, m_surfaceMaxExtent.width);
        needed.height = std::max(needed.height, m_surfaceMaxExtent.height);
    }
    const auto mapped = producerSurfaces.find(producerId);
    if (mapped != producerSurfaces.end()) {
        const std::shared_ptr<vk::video::dec::DecodeSurface> surface = m_decodeDevice->FindSurface(mapped->second);
        if (surface && (keepMapped || ((surface->format == m_surfaceFormat) && (surface->extent.width >= needed.width) &&
                                       (surface->extent.height >= needed.height)))) {
            *pId = mapped->second;
            return VK_SUCCESS;
        }
        // The producer reuses the id for a larger picture: its old picture is no reference any more.
        // The device frees the old image once no job or slot holds it.
        m_decodeDevice->DestroySurface(mapped->second);
        producerSurfaces.erase(mapped);
    }

    vk::video::dec::SurfaceCreateInfo createInfo;
    createInfo.format = m_surfaceFormat;
    createInfo.extent = needed;
    createInfo.pQueueFamilyIndices = m_surfaceQueueFamilies.data();
    createInfo.queueFamilyIndexCount = static_cast<uint32_t>(m_surfaceQueueFamilies.size());
    vk::video::dec::SurfaceId id = vk::video::dec::NoSurface;
    VkResult result = VK_SUCCESS;
    if (m_surfaceMode == SurfaceMode::Explicit) {
        // Profile-independent where the device has VK_KHR_video_maintenance1, as surfaces made before
        // the stream's profile is known are.
        createInfo.pProfiles = m_videoMaintenance1FeaturesSupported ? nullptr : m_surfaceProfile.GetProfileListInfo();
        result = m_decodeDevice->CreateSurfaces(createInfo, 1, &id);
    } else if (m_surfaceMode == SurfaceMode::Imported) {
#ifdef __linux__
        // A surface in memory from elsewhere: made exportable, exported as a dma-buf, imported as a new
        // surface, and the original destroyed, so the decode writes the imported memory.
        createInfo.pProfiles = m_surfaceProfile.GetProfileListInfo();
        createInfo.exportHandleTypes =
            m_surfaceImportOpaque ? VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT : VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
        createInfo.drmFormatModifier = m_surfaceDrmModifier;
        vk::video::dec::SurfaceId exported = vk::video::dec::NoSurface;
        vk::video::dec::SurfaceExportInfo exportInfo;
        result = m_decodeDevice->CreateSurfaces(createInfo, 1, &exported);
        if (result == VK_SUCCESS) {
            result = m_decodeDevice->ExportSurface(exported, &exportInfo);
            m_decodeDevice->DestroySurface(exported);
        }
        if (result == VK_SUCCESS) {
            vk::video::dec::SurfaceImportInfo importInfo;
            importInfo.source = m_surfaceImportOpaque ? vk::video::dec::SurfaceImportInfo::Source::OpaqueFd
                                                      : vk::video::dec::SurfaceImportInfo::Source::DmaBuf;
            importInfo.format = m_surfaceFormat;
            importInfo.extent = needed;
            importInfo.pProfiles = m_surfaceProfile.GetProfileListInfo();
            importInfo.fd = exportInfo.fd;
            importInfo.drmFormatModifier = exportInfo.drmFormatModifier;
            importInfo.allocationSize = exportInfo.allocationSize;
            importInfo.planeCount = exportInfo.planeCount;
            importInfo.pQueueFamilyIndices = createInfo.pQueueFamilyIndices;
            importInfo.queueFamilyIndexCount = createInfo.queueFamilyIndexCount;
            for (uint32_t p = 0; p < exportInfo.planeCount; p++) {
                importInfo.planeLayouts[p] = exportInfo.planeLayouts[p];
            }
            result = m_decodeDevice->ImportSurface(importInfo, &id);
            close(exportInfo.fd);
        }
#else
        result = VK_ERROR_FEATURE_NOT_PRESENT;
#endif
    } else {
        createInfo.pProfiles = m_surfaceProfile.GetProfileListInfo();
        createInfo.consumerUsage = m_implicitSurfaceUsage;
        std::shared_ptr<vk::video::dec::DecodeSurface> surface;
        result = m_decodeDevice->CreateSurfaceImage(createInfo, surface);
        if (result == VK_SUCCESS) {
            id = m_decodeDevice->AddSurface(std::move(surface));
        }
    }
    if (result != VK_SUCCESS) {
        LOG_ERROR("A surface of %u x %u could not be created (%d)\n", needed.width, needed.height, (int)result);
        return result;
    }
    producerSurfaces[producerId] = id;
    *pId = id;
    return VK_SUCCESS;
}

VkResult VkVideoDecoder::TranslatePacketSurfaces(const vk::video::dec::DecodePacket& packet,
                                                 vk::video::dec::DecodePacket& surfacePacket, SurfaceJob& job)
{
    using vk::video::dec::NoSurface;
    using vk::video::dec::SurfaceId;
    surfacePacket = packet;
    if ((m_surfaceMode == SurfaceMode::Context) && !m_contextImplicitSurfaces) {
        // The packet names the device's surfaces: the producer created or imported them.
        job.target = m_decodeDevice->FindSurface(packet.picture.target);
        if (!job.target) {
            LOG_ERROR("SubmitPicture(): surface %u does not exist\n", packet.picture.target);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        m_surfaceProducers[packet.picture.target] = packet.picture.target;
        if (packet.picture.output != NoSurface) {
            job.output = m_decodeDevice->FindSurface(packet.picture.output);
            if (!job.output) {
                LOG_ERROR("SubmitPicture(): output surface %u does not exist\n", packet.picture.output);
                return VK_ERROR_INITIALIZATION_FAILED;
            }
        } else if (packet.picture.flags.applyFilmGrain) {
            LOG_ERROR("SubmitPicture(): picture %u applies film grain and names no output surface\n", packet.picture.target);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        return VK_SUCCESS;
    }
    const bool pictureHasOwnExtent = (m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) ||
                                     (m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR);
    const VkExtent2D codedExtent = pictureHasOwnExtent ? packet.setup.codedExtent : m_codedExtent;

    // The second field of a pair is the picture its first field started: it keeps its surface.
    const bool secondField = (packet.picture.flags.fieldPic != 0) && (packet.picture.flags.secondField != 0);
    SurfaceId target = NoSurface;
    VkResult result = AcquireSurface(m_producerSurfaces, packet.picture.target, codedExtent, secondField, &target);
    if (result != VK_SUCCESS) {
        return result;
    }
    surfacePacket.picture.target = target;
    m_surfaceProducers[target] = packet.picture.target;
    job.target = m_decodeDevice->FindSurface(target);

    // The film-grain output: the surface of the producer's output picture when the packet names one,
    // or else a surface the decoder keeps for the target's output.
    if (packet.picture.output != NoSurface) {
        SurfaceId output = NoSurface;
        result = AcquireSurface(m_producerSurfaces, packet.picture.output, codedExtent, false, &output);
        if (result != VK_SUCCESS) {
            return result;
        }
        surfacePacket.picture.output = output;
        job.output = m_decodeDevice->FindSurface(output);
    } else if (packet.picture.flags.applyFilmGrain) {
        SurfaceId output = NoSurface;
        result = AcquireSurface(m_producerOutputSurfaces, packet.picture.target, codedExtent, false, &output);
        if (result != VK_SUCCESS) {
            return result;
        }
        surfacePacket.picture.output = output;
        job.output = m_decodeDevice->FindSurface(output);
    }

    for (uint32_t i = 0; i < packet.referenceCount; i++) {
        const SurfaceId producerId = packet.references[i].surface;
        const auto mapped = (producerId != NoSurface) ? m_producerSurfaces.find(producerId) : m_producerSurfaces.end();
        surfacePacket.references[i].surface = (mapped != m_producerSurfaces.end()) ? mapped->second : NoSurface;
    }
    return VK_SUCCESS;
}

VkResult VkVideoDecoder::CreateContextDpb(const VkVideoCoreProfile& profile, VkFormat format, VkExtent3D extent, uint32_t layers)
{
    // With coincide output the decode writes each picture into its DPB layer, as the setup and the
    // output picture, and a copy reads it out into the surface. Without it the decode writes the
    // output into the surface, and the DPB layers are references only: an image with DPB usage alone,
    // which is the format entry such a device reports, and the layout it gives reference pictures.
    const VkImageUsageFlags usage = (m_dpbAndOutputCoincide == VK_TRUE)
                                        ? (VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR |
                                           VK_IMAGE_USAGE_TRANSFER_SRC_BIT)
                                        : VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR;
    if (m_contextDpbImage && (m_contextDpbImage->GetImageCreateInfo().format == format) &&
        (m_contextDpbImage->GetImageCreateInfo().usage == usage) &&
        (m_contextDpbImage->GetImageCreateInfo().extent.width >= extent.width) &&
        (m_contextDpbImage->GetImageCreateInfo().extent.height >= extent.height) &&
        (m_contextDpbImage->GetImageCreateInfo().arrayLayers >= layers)) {
        return VK_SUCCESS;
    }
    // In the copy mode the copy family, where the decode family has no transfers, reads the image too.
    const uint32_t queueFamilies[2] = {static_cast<uint32_t>(m_vkDevCtx->GetVideoDecodeQueueFamilyIdx()),
                                       static_cast<uint32_t>(m_vkDevCtx->GetVideoDecodeCopyQueueFamilyIdx())};
    const bool shareWithCopy = (m_dpbAndOutputCoincide == VK_TRUE) && m_vkDevCtx->HasSeparateVideoDecodeCopyQueueFamily();
    VkImageCreateInfo createInfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    createInfo.pNext = profile.GetProfileListInfo();
    createInfo.imageType = VK_IMAGE_TYPE_2D;
    createInfo.format = format;
    createInfo.extent = {extent.width, extent.height, 1};
    createInfo.mipLevels = 1;
    createInfo.arrayLayers = layers;
    createInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    createInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    // No create flags: none is needed, and no flags is within what every format entry offers.
    createInfo.usage = usage;
    createInfo.sharingMode = shareWithCopy ? VK_SHARING_MODE_CONCURRENT : VK_SHARING_MODE_EXCLUSIVE;
    createInfo.queueFamilyIndexCount = shareWithCopy ? 2 : 1;
    createInfo.pQueueFamilyIndices = queueFamilies;
    createInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VkSharedBaseObj<VkImageResource> image;
    VkResult result = VkImageResource::Create(m_vkDevCtx, &createInfo, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, image);
    if (result != VK_SUCCESS) {
        return result;
    }
    std::vector<VkSharedBaseObj<VkImageResourceView>> views(layers);
    for (uint32_t layer = 0; layer < layers; layer++) {
        VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
        result = VkImageResourceView::Create(m_vkDevCtx, image, range, views[layer]);
        if (result != VK_SUCCESS) {
            return result;
        }
    }
    // A new DPB image holds no picture: the session that uses it starts with every slot inactive.
    m_contextDpbImage = image;
    m_contextDpbViews = std::move(views);
    m_contextDpbLayouts.assign(layers, VK_IMAGE_LAYOUT_UNDEFINED);
    return VK_SUCCESS;
}

void VkVideoDecoder::RecordPictureCopy(VkCommandBuffer commandBuffer, VkImage srcImage, uint32_t srcLayer, VkImageLayout srcLayout,
                                       VkImage dstImage, uint32_t dstLayer, VkImageLayout dstOldLayout,
                                       VkImageLayout dstFinalLayout, VkFormat format, VkExtent2D extent, bool onCopyFamily)
{
    const VkPipelineStageFlags2KHR decodeStage = onCopyFamily ? VK_PIPELINE_STAGE_2_NONE_KHR : VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
    const VkAccessFlags2KHR decodeWriteAccess = onCopyFamily ? 0 : VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
    const VkAccessFlags2KHR decodeAccess =
        onCopyFamily ? 0 : (VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
    const VkMpFormatInfo* formatInfo = YcbcrVkFormatInfo(format);
    VkImageCopy regions[2] = {};
    for (uint32_t plane = 0; plane < 2; plane++) {
        const VkImageAspectFlagBits aspect = (plane == 0) ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_PLANE_1_BIT;
        regions[plane].srcSubresource = {static_cast<VkImageAspectFlags>(aspect), 0, srcLayer, 1};
        regions[plane].dstSubresource = {static_cast<VkImageAspectFlags>(aspect), 0, dstLayer, 1};
        regions[plane].extent = {extent.width, extent.height, 1};
        if ((plane == 1) && (formatInfo != nullptr)) {
            if (formatInfo->planesLayout.secondaryPlaneSubsampledX) {
                regions[plane].extent.width = (extent.width + 1) / 2;
            }
            if (formatInfo->planesLayout.secondaryPlaneSubsampledY) {
                regions[plane].extent.height = (extent.height + 1) / 2;
            }
        }
    }
    const VkImageSubresourceRange srcRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, srcLayer, 1};
    const VkImageSubresourceRange dstRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, dstLayer, 1};
    const VkImageMemoryBarrier2KHR beforeCopy[2] = {
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, nullptr, decodeStage, decodeWriteAccess, VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR,
         VK_ACCESS_2_TRANSFER_READ_BIT_KHR, srcLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
         VK_QUEUE_FAMILY_IGNORED, srcImage, srcRange},
        // The destination's earlier readers and writers ran on this queue before this decode.
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, nullptr, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR,
         VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR, dstOldLayout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
         VK_QUEUE_FAMILY_IGNORED, dstImage, dstRange},
    };
    VkDependencyInfoKHR dependencyInfo = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
    dependencyInfo.imageMemoryBarrierCount = 2;
    dependencyInfo.pImageMemoryBarriers = beforeCopy;
    m_vkDevCtx->CmdPipelineBarrier2KHR(commandBuffer, &dependencyInfo);

    m_vkDevCtx->CmdCopyImage(commandBuffer, srcImage, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dstImage,
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2, regions);

    // The source goes back to the decodes that reference it; the destination to its readers.
    const VkImageMemoryBarrier2KHR afterCopy[2] = {
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, nullptr, VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, 0, decodeStage, decodeAccess,
         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, srcLayout, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, srcImage, srcRange},
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, nullptr, VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR,
         VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
         VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, dstFinalLayout,
         VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dstImage, dstRange},
    };
    dependencyInfo.pImageMemoryBarriers = afterCopy;
    m_vkDevCtx->CmdPipelineBarrier2KHR(commandBuffer, &dependencyInfo);
}

VkResult vk::video::dec::VkVideoDecodeDevice::CreateContext(const DecodeContextCreateInfo& info,
                                                           VkSharedBaseObj<IDecodeContext>& context)
{
    return VkVideoDecoder::CreateContext(shared_from_this(), info, context);
}
