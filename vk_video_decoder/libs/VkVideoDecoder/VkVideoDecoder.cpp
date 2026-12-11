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

#include "VkVideoCore/VulkanVideoCapabilities.h"
#include "VkVideoDecoder/VkVideoDecoder.h"
#include "nvidia_utils/vulkan/ycbcrvkinfo.h"
#include "VkCodecUtils/VkDrmFormatModifierUtils.h"
#include "Logger.h"

#undef max
#undef min

#define GPU_ALIGN(x) (((x) + 0xff) & ~0xff)

const uint64_t gFenceTimeout = 100 * 1000 * 1000 /* 100 mSec */;
const uint64_t gLongTimeout  = 1000 * 1000 * 1000 /* 1000 mSec */;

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
int32_t VkVideoDecoder::StartVideoSequence(VkParserDetectedVideoFormat* pVideoFormat)
{
    m_videoSequenceResult = VK_SUCCESS;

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

    uint32_t numDecodeSurfaces = std::max(m_videoFrameBuffer->GetCurrentNumberQueueSlots(),
                                          (pVideoFormat->minNumDecodeSurfaces + m_numDecodeImagesInFlight));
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
        // CreateDecoder() has been called before, and now there's possible config change
        m_vkDevCtx->MultiThreadedQueueWaitIdle(VulkanDeviceContext::DECODE, m_currentVideoQueueIndx);

        if (*m_vkDevCtx) {
            m_vkDevCtx->DeviceWaitIdle();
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

    const VkExtent2D sessionMaxCodedExtent{imageExtent.width, imageExtent.height};

    // The session's DPB slots: the sequence's, and for a sequence that reconfigures the current one
    // at least the current session's, as the parser adapter keeps its larger slot range then
    // (DpbSlots::Init). A smaller session would take slot indices at or above its maxDpbSlots.
    uint32_t sessionMaxDpbSlots = maxDpbSlotCount;
    if (pVideoFormat->sequenceUpdate && m_videoSession) {
        sessionMaxDpbSlots = std::max(sessionMaxDpbSlots, m_videoSession->GetMaxDpbSlots());
    }
    sessionMaxDpbSlots = std::min(sessionMaxDpbSlots, videoCapabilities.maxDpbSlots);
    // The active reference pictures: one per DPB slot, up to 16 references. A session that decodes
    // fields takes every one the device allows, as a reference to both fields of a frame counts twice
    // (VUID-vkCmdDecodeVideoKHR-activeReferencePictureCount-07150). The compatibility check asks for
    // the counts the session is created with, so an unchanged sequence keeps its session.
    uint32_t sessionMaxActiveReferencePictures = pVideoFormat->canUseFields ?
            videoCapabilities.maxActiveReferencePictures :
            std::min<uint32_t>(sessionMaxDpbSlots, VkParserPerFrameDecodeParameters::MAX_DPB_REF_SLOTS);
    sessionMaxActiveReferencePictures = std::min(sessionMaxActiveReferencePictures, videoCapabilities.maxActiveReferencePictures);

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

        // If the compute filter is not enabled and we need linear images

        // In distinct mode the decoder writes a linear output image directly when the device
        // reports VK_IMAGE_TILING_LINEAR for decode output images of the output format.
        bool linearDecodeOutput = false;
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

    if (m_dumpDecodeData) {
        LOG_S_INFO << "Allocating Video Device Memory" << std::endl
                  << "Allocating " << numDecodeSurfaces << " Num Decode Surfaces and "
                  << maxDpbSlotCount << " Video Device Memory Images for DPB " << std::endl
                  << imageExtent.width << " x " << imageExtent.height << std::endl;
    }

    const uint32_t maxDecodeFramesCount = std::max(numDecodeSurfaces, m_videoFrameBuffer->GetCurrentNumberQueueSlots());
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
    const VkImageSubresourceRange srcRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, srcPictureResourceInfo.baseArrayLayer, 1};
    const VkImageSubresourceRange dstRange{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, dstPictureResourceInfo.baseArrayLayer, 1};
    const VkImageMemoryBarrier2KHR beforeCopy[2] = {
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, nullptr,
         VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR,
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
         VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR, VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR,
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

/* Callback function to be registered for getting a callback when a decoded
 * frame is ready to be decoded. Return value from HandlePictureDecode() are
 * interpreted as: 0: fail, >=1: suceeded
 */
int VkVideoDecoder::DecodePictureWithParameters(VkParserPerFrameDecodeParameters* pCurrFrameDecParams,
                                                VkParserDecodePictureInfo* pDecodePictureInfo)
{
    if (!m_videoSession) {
        assert(!"Decoder not initialized!");
        return -1;
    }

    assert((m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) ||
           (pDecodePictureInfo->flags.applyFilmGrain == VK_FALSE));

    int32_t currPicIdx = pCurrFrameDecParams->currPicIdx;
    assert((uint32_t)currPicIdx < m_videoFrameBuffer->GetCurrentNumberQueueSlots());

    int32_t picNumInDecodeOrder = (int32_t)(uint32_t)m_decodePicCount;
    if (m_dumpDecodeData) {
        LOG_S_INFO << "currPicIdx: " << currPicIdx << ", currentVideoQueueIndx: " << m_currentVideoQueueIndx << ", decodePicCount: " << m_decodePicCount << std::endl;
    }
    m_videoFrameBuffer->SetPicNumInDecodeOrder(currPicIdx, picNumInDecodeOrder);

    NvVkDecodeFrameDataSlot frameDataSlot;
    int32_t retPicIdx = GetCurrentFrameData((uint32_t)currPicIdx, frameDataSlot);
    assert(retPicIdx == currPicIdx);

    if (retPicIdx != currPicIdx) {
        LOG_ERROR("DecodePictureWithParameters() retPicIdx(%d) != currPicIdx(%d)\n", retPicIdx, currPicIdx);
    }

    assert(pCurrFrameDecParams->bitstreamData->GetMaxSize() >= pCurrFrameDecParams->bitstreamDataLen);

    pCurrFrameDecParams->decodeFrameInfo.srcBuffer = pCurrFrameDecParams->bitstreamData->GetBuffer();
    assert(pCurrFrameDecParams->firstSliceIndex == 0);

    // Verify bitstream buffer alignment invariants.
    // The parser's buffer management (swapBitstreamBuffer / GetBitstreamBuffer) ensures:
    //   - Buffers are allocated with size rounded up to minBitstreamBufferSizeAlignment
    //   - Residual data is copied to offset 0 of a new aligned buffer
    //   - bitstreamDataOffset is 0 for H.264/H.265/AV1 (set in end_of_picture)
    //   - VP9 aligns offset in the parser (VulkanVP9Decoder.cpp:261)
    const VkDeviceSize sizeAlignment   = pCurrFrameDecParams->bitstreamData->GetSizeAlignment();
    const VkDeviceSize bufferMaxSize   = pCurrFrameDecParams->bitstreamData->GetMaxSize();

    // srcBufferOffset: must be 0 (H.264/H.265/AV1) or aligned (VP9).
    // These codecs don't use non-zero offsets in the parser's end_of_picture.
    VkDeviceSize srcOffset = pCurrFrameDecParams->bitstreamDataOffset;
    assert((srcOffset & (pCurrFrameDecParams->bitstreamData->GetOffsetAlignment() - 1)) == 0 &&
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
    const VkDeviceSize srcRange = pCurrFrameDecParams->bitstreamDataLen;
    VkDeviceSize alignedRange = (srcRange + (sizeAlignment - 1)) & ~(sizeAlignment - 1);
    if (srcOffset + alignedRange > bufferMaxSize) {
        alignedRange = bufferMaxSize - srcOffset;
    }

    pCurrFrameDecParams->decodeFrameInfo.srcBufferOffset = srcOffset;
    pCurrFrameDecParams->decodeFrameInfo.srcBufferRange  = alignedRange;

    VkVideoBeginCodingInfoKHR decodeBeginInfo = { VK_STRUCTURE_TYPE_VIDEO_BEGIN_CODING_INFO_KHR };

    decodeBeginInfo.videoSession = m_videoSession->GetVideoSession();

    assert(pCurrFrameDecParams->decodeFrameInfo.srcBuffer);
    const VkBufferMemoryBarrier2KHR bitstreamBufferMemoryBarrier = {
        VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2_KHR,
        nullptr,
        VK_PIPELINE_STAGE_2_HOST_BIT,          // srcStageMask: HOST_WRITE requires HOST stage (VUID-03917)
        VK_ACCESS_2_HOST_WRITE_BIT_KHR,
        VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR,
        VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR,
        VK_QUEUE_FAMILY_IGNORED,  // srcQueueFamilyIndex - no ownership transfer
        VK_QUEUE_FAMILY_IGNORED,  // dstQueueFamilyIndex - no ownership transfer
        pCurrFrameDecParams->decodeFrameInfo.srcBuffer,
        pCurrFrameDecParams->decodeFrameInfo.srcBufferOffset,
        pCurrFrameDecParams->decodeFrameInfo.srcBufferRange
    };

    uint32_t baseArrayLayer = (m_useImageArray || m_useImageViewArray) ? pCurrFrameDecParams->currPicIdx : 0;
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
    VkImageMemoryBarrier2KHR imageBarriers[VkParserPerFrameDecodeParameters::MAX_DPB_REF_AND_SETUP_SLOTS];

    VulkanVideoFrameBuffer::PictureResourceInfo dpbSetupPictureResourceInfo = VulkanVideoFrameBuffer::PictureResourceInfo();
    int resourceIndexDpb = m_videoFrameBuffer->GetCurrentImageResourceByIndex(
                                                          pCurrFrameDecParams->currPicIdx,
                                                          m_imageSpecsIndex.decodeDpb,
                                                          &pCurrFrameDecParams->dpbSetupPictureResource,
                                                          &dpbSetupPictureResourceInfo,
                                                          VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR);

    if (pCurrFrameDecParams->currPicIdx != resourceIndexDpb) {
        assert(!"GetImageResourcesByIndex has failed");
    }

    pCurrFrameDecParams->dpbSetupPictureResource.codedOffset = { 0, 0 }; // FIXME: This parameter must to be adjusted based on the interlaced mode.
    // A VP9 or AV1 picture has a size of its own, which changes inside the sequence and which the
    // parser adapter sets for the picture and each of its references. The other codecs code the
    // sequence's.
    const bool pictureHasOwnExtent = (m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) ||
                                     (m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR);
    if (!pictureHasOwnExtent) {
        pCurrFrameDecParams->dpbSetupPictureResource.codedExtent = m_codedExtent;
    }

    if (dpbSetupPictureResourceInfo.currentImageLayout == VK_IMAGE_LAYOUT_UNDEFINED) {
        imageBarriers[numDpbBarriers] = dpbBarrierTemplates[0];
        imageBarriers[numDpbBarriers].oldLayout = dpbSetupPictureResourceInfo.currentImageLayout;
        imageBarriers[numDpbBarriers].newLayout = VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR;
        imageBarriers[numDpbBarriers].image = dpbSetupPictureResourceInfo.image;
        imageBarriers[numDpbBarriers].subresourceRange.baseMipLevel = dpbSetupPictureResourceInfo.baseMipLevel;
        imageBarriers[numDpbBarriers].dstAccessMask = VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
        assert(imageBarriers[numDpbBarriers].image);
        numDpbBarriers++;
    }

    // Decoder's output picture resource, if enabled
    VkVideoPictureResourceInfoKHR* pOutputPictureResource = &pCurrFrameDecParams->decodeFrameInfo.dstPictureResource;
    // Decoder's output output picture resource info, if enabled
    VulkanVideoFrameBuffer::PictureResourceInfo currentOutputPictureResourceInfo = VulkanVideoFrameBuffer::PictureResourceInfo();
    const VulkanVideoFrameBuffer::PictureResourceInfo* pOutputPictureResourceInfo = &dpbSetupPictureResourceInfo;

    // If the implementation does not support dpb and output image coincide, use a separate image for the output.
    // Also, when FG is enabled and applied, the output is always used for the FG post-processed data.
    const bool useSeparateDecodeOutput = ((m_dpbAndOutputCoincide == VK_FALSE) ||
                                          (pDecodePictureInfo->flags.applyFilmGrain == VK_TRUE));

    if (useSeparateDecodeOutput) {

        assert(m_useSeparateOutputImages != VK_FALSE);

        int resourceIndexOut = m_videoFrameBuffer->GetCurrentImageResourceByIndex(
                                                              pCurrFrameDecParams->currPicIdx,
                                                              m_imageSpecsIndex.decodeOut,
                                                              pOutputPictureResource,
                                                              &currentOutputPictureResourceInfo,
                                                              VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR);

        // When the pOutputPictureResource is set, the pOutputPictureResourceInfo is also needed.
        pOutputPictureResourceInfo = &currentOutputPictureResourceInfo;

        if (pCurrFrameDecParams->currPicIdx != resourceIndexOut) {
            assert(!"GetImageResourcesByIndex has failed");
        }

        pOutputPictureResource->codedOffset = { 0, 0 }; // FIXME: This parameter must to be adjusted based on the interlaced mode.
        if (!pictureHasOwnExtent) {
            pOutputPictureResource->codedExtent = m_codedExtent;
        } else {
            pOutputPictureResource->codedExtent = pCurrFrameDecParams->dpbSetupPictureResource.codedExtent;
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
        pCurrFrameDecParams->decodeFrameInfo.dstPictureResource = pCurrFrameDecParams->dpbSetupPictureResource;

        // Also, when we are copying the output we need to know which layer is used for the current frame.
        // This is if a multi-layered image is used for the DPB and the output (since they coincide).
        pDecodePictureInfo->imageLayerIndex = pCurrFrameDecParams->dpbSetupPictureResource.baseArrayLayer;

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
                                                                 pCurrFrameDecParams->currPicIdx,
                                                                 filterOutImageSpecsIndex,
                                                                 pFrameFilterOutResource,
                                                                 pFrameFilterOutResourceInfo,
                                                                 VK_IMAGE_LAYOUT_GENERAL);

        if (pCurrFrameDecParams->currPicIdx != resourceIndexFilter) {
            assert(!"GetImageResourcesByIndex has failed");
        }

        // Track if filter output needs layout transition (used later in filter cmd buf)
        // Note: don't record the barrier here — the filter runs on the COMPUTE queue,
        // so the barrier must be in the filter's command buffer, not the decode's.
    }

    VulkanVideoFrameBuffer::PictureResourceInfo pictureResourcesInfo[VkParserPerFrameDecodeParameters::MAX_DPB_REF_AND_SETUP_SLOTS];
    memset(&pictureResourcesInfo[0], 0, sizeof(pictureResourcesInfo));
    const int8_t* pGopReferenceImagesIndexes = pCurrFrameDecParams->pGopReferenceImagesIndexes;
    if (pCurrFrameDecParams->numGopReferenceSlots != 0) {
        int dpbResourceIndex = m_videoFrameBuffer->GetImageResourcesByIndex(
                                                       pCurrFrameDecParams->numGopReferenceSlots,
                                                       pGopReferenceImagesIndexes,
                                                       m_imageSpecsIndex.decodeDpb,
                                                       pCurrFrameDecParams->pictureResources,
                                                       pictureResourcesInfo,
                                                       VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR);

        if (pCurrFrameDecParams->numGopReferenceSlots != dpbResourceIndex) {
            assert(!"GetImageResourcesByIndex has failed");
        }

        for (int32_t resId = 0; resId < pCurrFrameDecParams->numGopReferenceSlots; resId++) {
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

                // A VP9 or AV1 reference keeps the size it was coded at, which the parser adapter sets.
                if (!pictureHasOwnExtent) {
                    pCurrFrameDecParams->pictureResources[resId].codedExtent = m_codedExtent;
                }
                // FIXME: This parameter must to be adjusted based on the interlaced mode.
                pCurrFrameDecParams->pictureResources[resId].codedOffset = { 0, 0 };
            }

            if (m_dumpDecodeData) {
                LOG_S_INFO << "\tdpb: " << (int)pCurrFrameDecParams->pGopReferenceImagesIndexes[resId]
                                       << ", DpbInfo: " << pOutputPictureResource->codedExtent.width << " x "
                                       << pOutputPictureResource->codedExtent.height << " with layout "
                                       << ((pictureResourcesInfo[resId].currentImageLayout == VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR) ? "DPB" : "INVALID")
                                       << std::endl;
            }
        }
    }

    // The pictures begin-coding binds: the reference slots, and the setup picture with slot index -1.
    decodeBeginInfo.referenceSlotCount = pCurrFrameDecParams->beginCodingReferenceSlotCount;
    decodeBeginInfo.pReferenceSlots = pCurrFrameDecParams->pBeginCodingReferenceSlots;

    m_imageSpecsIndex.displayOut = ((m_dpbAndOutputCoincide == VK_TRUE) &&
                                    !(pDecodePictureInfo->flags.applyFilmGrain == VK_TRUE)) ?
                                       m_imageSpecsIndex.decodeDpb :
                                       m_imageSpecsIndex.decodeOut;

    if (m_enableDecodeComputeFilter == VK_TRUE) {
        // If we are using the filter, then display the result after the filter
        m_imageSpecsIndex.filterIn = m_imageSpecsIndex.displayOut;
        m_imageSpecsIndex.displayOut = m_imageSpecsIndex.filterOut;
    }


    if (pDecodePictureInfo->flags.unpairedField) {
        // assert(pFrameSyncinfo->frameCompleteSemaphore == VkSemaphore());
        pDecodePictureInfo->flags.syncFirstReady = true;
    }
    // FIXME: the below sequence for interlaced synchronization.
    pDecodePictureInfo->flags.syncToFirstField = false;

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
    if (!pCurrFrameDecParams->useInlinedPictureParameters) {
        if (m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
            VkSharedBaseObj<VkVideoRefCountBase> currentVkPictureParameters;
            bool valid = pCurrFrameDecParams->pStdSps &&
                           pCurrFrameDecParams->pStdSps->GetClientObject(currentVkPictureParameters);
            assert(valid);
            if (!valid) {
                return -1;
            }
            VkParserVideoPictureParameters* pOwnerPictureParameters =
                VkParserVideoPictureParameters::VideoPictureParametersFromBase(currentVkPictureParameters.get());

            assert(pCurrFrameDecParams->pStdSps->GetStdType() == StdVideoPictureParametersSet::TYPE_AV1_SPS);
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
                return -1;
            }
            assert(pOwnerPictureParameters->HasAv1PpsId(0));

            decodeBeginInfo.videoSessionParameters = *pOwnerPictureParameters;
        } else if (m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR ||
                   m_videoFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {

            VkSharedBaseObj<VkVideoRefCountBase> currentVkPictureParameters;
            bool valid = pCurrFrameDecParams->pStdPps &&
                           pCurrFrameDecParams->pStdPps->GetClientObject(currentVkPictureParameters);
            assert(currentVkPictureParameters && valid);
            if (!(currentVkPictureParameters && valid)) {
                return -1;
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
                return -1;
            }
            bool isSps = false;
            int32_t spsId = pCurrFrameDecParams->pStdPps->GetSpsId(isSps);
            assert(!isSps);
            assert(spsId >= 0);
            assert(pOwnerPictureParameters->HasSpsId(spsId));
            bool isPps = false;
            int32_t ppsId = pCurrFrameDecParams->pStdPps->GetPpsId(isPps);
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
        pCurrFrameDecParams->bitstreamData,
        FindPictureParametersSet(pCurrFrameDecParams->pStdPps),
        FindPictureParametersSet(pCurrFrameDecParams->pStdSps),
        FindPictureParametersSet(pCurrFrameDecParams->pStdVps),
        filterCmdBuffer,
        boundPictureParameters);
    int32_t retVal = m_videoFrameBuffer->QueuePictureForDecode(currPicIdx, pDecodePictureInfo,
                                                               &referencedObjectsInfo,
                                                               &frameSynchronizationInfo);
    if (currPicIdx != retVal) {
        assert(!"QueuePictureForDecode has failed");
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

    m_vkDevCtx->BeginCommandBuffer(frameDataSlot.commandBuffer, &beginInfo);

    if (frameSynchronizationInfo.queryPool) {
        m_vkDevCtx->CmdResetQueryPool(frameDataSlot.commandBuffer, frameSynchronizationInfo.queryPool,
                                      frameSynchronizationInfo.startQueryId, frameSynchronizationInfo.numQueries);
    }

    if (m_syncTestBitstreamCopy) {
        // Transfer commands are only allowed outside the video coding scope.
        RecordSyncTestBitstreamCopy(frameDataSlot.commandBuffer, frameDataSlot.slot,
                                    pCurrFrameDecParams->bitstreamData,
                                    pCurrFrameDecParams->decodeFrameInfo);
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
            inlineQueryInfo.pNext = pCurrFrameDecParams->decodeFrameInfo.pNext;
            pCurrFrameDecParams->decodeFrameInfo.pNext = &inlineQueryInfo;
        } else
#endif // VK_KHR_video_maintenance1
        {
            m_vkDevCtx->CmdBeginQuery(frameDataSlot.commandBuffer, frameSynchronizationInfo.queryPool,
                                      frameSynchronizationInfo.startQueryId, VkQueryControlFlags());
        }
    }

    m_vkDevCtx->CmdDecodeVideoKHR(frameDataSlot.commandBuffer, &pCurrFrameDecParams->decodeFrameInfo);

    if ((frameSynchronizationInfo.queryPool != VK_NULL_HANDLE) && (m_videoMaintenance1FeaturesSupported == 0)) {
        m_vkDevCtx->CmdEndQuery(frameDataSlot.commandBuffer, frameSynchronizationInfo.queryPool,
                                frameSynchronizationInfo.startQueryId);
    }

    VkVideoEndCodingInfoKHR decodeEndInfo = { VK_STRUCTURE_TYPE_VIDEO_END_CODING_INFO_KHR };
    m_vkDevCtx->CmdEndVideoCodingKHR(frameDataSlot.commandBuffer, &decodeEndInfo);

    if (m_useTransferOperation == VK_TRUE) {

        assert((pOutputPictureResource != nullptr) && (pOutputPictureResourceInfo != nullptr));

        CopyOptimalToLinearImage(frameDataSlot.commandBuffer,
                                 *pOutputPictureResource,
                                 *pOutputPictureResourceInfo,
                                 useSeparateDecodeOutput ? VK_IMAGE_LAYOUT_VIDEO_DECODE_DST_KHR :
                                                           VK_IMAGE_LAYOUT_VIDEO_DECODE_DPB_KHR,
                                 *pFrameFilterOutResource,
                                 *pFrameFilterOutResourceInfo,
                                 &frameSynchronizationInfo);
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

    const uint32_t waitSemaphoreMaxCount = 3;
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
    } else if (videoDecodeCompleteSemaphore != VK_NULL_HANDLE) {
        // Without filter: signal the TL semaphore directly from the decoder.
        // The decoder is the only signaler, so TL values are monotonically increasing.
        signalSemaphoreInfos[signalSemaphoreCount].sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR;
        signalSemaphoreInfos[signalSemaphoreCount].pNext = nullptr;
        signalSemaphoreInfos[signalSemaphoreCount].semaphore = videoDecodeCompleteSemaphore;
        signalSemaphoreInfos[signalSemaphoreCount].value = frameSynchronizationInfo.decodeCompleteTimelineValue;
        signalSemaphoreInfos[signalSemaphoreCount].stageMask = VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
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
        return -1;
    }

    if (m_dumpDecodeData) {
        LOG_S_INFO << "\t +++++++++++++++++++++++++++< " << currPicIdx << " >++++++++++++++++++++++++++++++" << std::endl;
        LOG_S_INFO << "\t => Decode Submitted for CurrPicIdx: " << currPicIdx << std::endl
                  << "\t\tm_nPicNumInDecodeOrder: " << picNumInDecodeOrder << "\t\tframeCompleteFence " << videoDecodeCompleteFence
                  << "\t\tvideoDecodeCompleteSemaphore " << videoDecodeCompleteSemaphore << "\t\tdstImageView "
                  << pCurrFrameDecParams->decodeFrameInfo.dstPictureResource.imageViewBinding << std::endl;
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
    if (pDecodePictureInfo->flags.fieldPic && (frameCompleteFence != VK_NULL_HANDLE)) {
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
            return -1;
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
        outputImageResource.codedExtent = pCurrFrameDecParams->decodeFrameInfo.dstPictureResource.codedExtent;
        assert(outputImageView);
        assert(inputImageView->GetImageView() != outputImageView->GetImageView());
        assert(inputImageView->GetPlaneImageView(0) != outputImageView->GetPlaneImageView(0));
        assert(inputImageView->GetPlaneImageView(1) != outputImageView->GetPlaneImageView(1));

        assert(pCurrFrameDecParams->decodeFrameInfo.dstPictureResource.imageViewBinding == inputImageView->GetImageView());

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
                                                  &pCurrFrameDecParams->decodeFrameInfo.dstPictureResource,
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

    return currPicIdx;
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

void VkVideoDecoder::Deinitialize()
{
    if (m_vkDevCtx == nullptr) {
        return;
    }

    if (*m_vkDevCtx) {
        m_vkDevCtx->DeviceWaitIdle();
    }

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
    m_videoFrameBuffer = nullptr;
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
}

VkVideoDecoder::~VkVideoDecoder()
{
    Deinitialize();
}

