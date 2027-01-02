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

#include <assert.h>
#include <stdarg.h>
#include <iostream>
#include <mutex>
#include <queue>
#include <sstream>
#include <stdint.h>
#include <string.h>
#include <string>
#include <vector>
#include <atomic>
#include <thread>
#include <condition_variable>
#include <fstream>
#include <inttypes.h>

#include "VkCodecUtils/Helpers.h"
#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkVideoCore/VulkanVideoCapabilities.h"
#include "VkVideoCore/VkVideoCoreProfile.h"
#include "VulkanVideoProcessor.h"
#include "vulkan_interfaces.h"
#include "nvidia_utils/vulkan/ycbcrvkinfo.h"
#include "Logger.h"
#include "vkvideo_packet/PacketRecord.h"

// The profile idc of a decode codec's base profile, which with 8-bit 4:2:0 names the profile a
// decoder of the codec supports first.
static uint32_t BaseDecodeProfileIdc(VkVideoCodecOperationFlagBitsKHR codec)
{
    switch (codec) {
    case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
        return STD_VIDEO_H264_PROFILE_IDC_HIGH;
    case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
        return STD_VIDEO_H265_PROFILE_IDC_MAIN;
    case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
        return STD_VIDEO_AV1_PROFILE_MAIN;
    case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
        return STD_VIDEO_VP9_PROFILE_0;
    default:
        return 0;
    }
}

VkResult VulkanVideoProcessor::Initialize(const VulkanDeviceContext* vkDevCtx,
                                          VkSharedBaseObj<VideoStreamDemuxer>& videoStreamDemuxer,
                                          VkSharedBaseObj<VkVideoFrameOutput>& frameToFile,
                                          DecoderConfig& programConfig)
{

    int32_t videoQueueIndx =  programConfig.queueId;
    const uint32_t loopCount = programConfig.loopCount;
    const uint32_t startFrame = 0;
    const int32_t  maxFrameCount = programConfig.maxFrameCount;
    const int32_t numDecodeImagesInFlight = std::max(programConfig.numDecodeImagesInFlight, 4);
    const int32_t numDecodeImagesToPreallocate = programConfig.numDecodeImagesToPreallocate;
    const int32_t numBitstreamBuffersToPreallocate = std::max(programConfig.numBitstreamBuffersToPreallocate, 4);
    const bool enableHwLoadBalancing = programConfig.enableHwLoadBalancing;
    const bool enablePostProcessFilter = (programConfig.enablePostProcessFilter >= 0);
    const bool enableDisplayPresent = (programConfig.noPresent == false);
    const bool enableExternalConsumerExport = (programConfig.enableExternalConsumerExport != 0);
    const  VulkanFilterYuvCompute::FilterType postProcessFilterType = enablePostProcessFilter ?
            (VulkanFilterYuvCompute::FilterType)programConfig.enablePostProcessFilter :
                                                      VulkanFilterYuvCompute::YCBCRCOPY;
    const bool verbose = false;

    if (vkDevCtx->GetVideoDecodeQueue(videoQueueIndx) == VkQueue()) {
        LOG_S_ERROR << "videoQueueIndx is out of bounds: " << videoQueueIndx <<
                     " Max decode queues: " << vkDevCtx->GetVideoDecodeNumQueues() << std::endl;
        assert(!"Invalid Video Queue");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    Deinit();

    assert(vkDevCtx);
    m_vkDevCtx = vkDevCtx;

    assert(videoStreamDemuxer);
    m_videoStreamDemuxer = videoStreamDemuxer;

    m_usesStreamDemuxer = m_videoStreamDemuxer->IsStreamDemuxerEnabled();
    m_usesFramePreparser = m_videoStreamDemuxer->HasFramePreparser();

    if (verbose) {
        m_videoStreamDemuxer->DumpStreamParameters();
    }

    m_frameToFile = frameToFile;
    m_contextMode = (programConfig.decodeSurfaces == 4) || (programConfig.decodeSurfaces == 5);
    m_contextExplicit = (programConfig.decodeSurfaces == 5);
    m_explicitSurfaces.fill(vk::video::dec::NoSurface);

    VkResult result = VK_SUCCESS;
    if (m_contextMode) {
        // No frame buffer: the display queue shows the decode context's surfaces, which nothing
        // samples or exports, and the compute filter reads frame buffer images.
        if (enablePostProcessFilter || enableDisplayPresent || enableExternalConsumerExport || enableHwLoadBalancing ||
            programConfig.syncTestBitstreamCopy || programConfig.contextDpb) {
            LOG_ERROR("--decodeSurfaces context takes --noPresent, and no filter, export, load balancing, sync test "
                      "or --contextDpb\n");
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        result = InitializeContextMode(videoQueueIndx);
        if (result != VK_SUCCESS) {
            LOG_ERROR("The decode context could not be created: %d\n", result);
            return result;
        }
        if (programConfig.surfaceAccessReader) {
            result = StartSurfaceReader();
            if (result != VK_SUCCESS) {
                LOG_ERROR("--surfaceAccessReader takes --decodeSurfaces context-explicit, --surfaceSharing and a compute queue\n");
                return result;
            }
        }
        if (programConfig.contextStressIterations != 0) {
            result = ContextStressTest(programConfig.contextStressIterations);
            if (result != VK_SUCCESS) {
                return result;
            }
        }
    } else {
        result = VulkanVideoFrameBuffer::Create(vkDevCtx, m_vkVideoFrameBuffer);
        assert(result == VK_SUCCESS);
        if (result != VK_SUCCESS) {
            LOG_ERROR("Create VulkanVideoFrameBuffer result: 0x%x\n", result);
            return result;
        }
    }

    uint32_t enableDecoderFeatures = 0;
    if (!!m_frameToFile) {
        enableDecoderFeatures |= VkVideoDecoder::ENABLE_LINEAR_OUTPUT;
    }

    if (enableHwLoadBalancing) {
        enableDecoderFeatures |= VkVideoDecoder::ENABLE_HW_LOAD_BALANCING;
    }

    if (programConfig.syncTestBitstreamCopy) {
        enableDecoderFeatures |= VkVideoDecoder::ENABLE_SYNC_TEST_BITSTREAM_COPY;
    }

    if (programConfig.syncTestGpuOnlyBitstream) {
        enableDecoderFeatures |= VkVideoDecoder::ENABLE_SYNC_TEST_GPU_ONLY_BITSTREAM;
    }

    if (programConfig.preferDistinctOutput) {
        enableDecoderFeatures |= VkVideoDecoder::ENABLE_PREFER_DISTINCT_OUTPUT;
    }

    if (enablePostProcessFilter) {
        enableDecoderFeatures |= VkVideoDecoder::ENABLE_POST_PROCESS_FILTER;
    }

    if (enableDisplayPresent) {
        enableDecoderFeatures |= VkVideoDecoder::ENABLE_GRAPHICS_TEXTURE_SAMPLING;
    }

    if (enableExternalConsumerExport) {
        enableDecoderFeatures |= VkVideoDecoder::ENABLE_EXTERNAL_CONSUMER_EXPORT;
    }

    const bool exportPreferCompressed = (programConfig.exportPreferCompressed != 0);
    const bool exportSmallestBlockHeight = (programConfig.exportPreferSmallestBlockHeight != 0);

    if (!m_contextMode) {
        result = VkVideoDecoder::Create(vkDevCtx,
                                    m_vkVideoFrameBuffer,
                                    videoQueueIndx,
                                    enableDecoderFeatures,
                                    postProcessFilterType,
                                    numDecodeImagesInFlight,
                                    numDecodeImagesToPreallocate,
                                    numBitstreamBuffersToPreallocate,
                                    m_vkVideoDecoder);
        m_decodeContext = m_vkVideoDecoder;
    }
    assert(result == VK_SUCCESS);
    if (result == VK_SUCCESS && m_vkVideoDecoder) {
        m_vkVideoDecoder->SetExportPreferences(exportPreferCompressed, exportSmallestBlockHeight);
    }
    if ((result == VK_SUCCESS) && (programConfig.decodeSurfaces != 0) && !m_contextMode) {
        VkSharedBaseObj<vk::video::dec::VkVideoDecodeDevice> decodeDevice;
        result = vk::video::dec::VkVideoDecodeDevice::Create(vkDevCtx, decodeDevice);
        if (result == VK_SUCCESS) {
            const VkVideoDecoder::SurfaceMode modes[] = {VkVideoDecoder::SurfaceMode::FrameBuffer, VkVideoDecoder::SurfaceMode::Implicit,
                                                         VkVideoDecoder::SurfaceMode::Explicit, VkVideoDecoder::SurfaceMode::Imported};
            result = m_vkVideoDecoder->SetSurfaceMode(modes[programConfig.decodeSurfaces], programConfig.contextDpb != 0, decodeDevice);
            m_decodeDevice = decodeDevice;
            if (programConfig.surfaceSharing) {
                m_vkVideoDecoder->SetSurfaceQueueFamilies(SharingQueueFamilies());
            }
            m_vkVideoDecoder->SetSurfaceImportDmaBuf(programConfig.importDmaBuf);
        }
        if (result != VK_SUCCESS) {
            LOG_ERROR("The decode surfaces could not be set up: %d\n", result);
            return result;
        }
    }
    if (result != VK_SUCCESS) {
        LOG_ERROR("Create VkVideoDecoder result: 0x%x\n", result);
        return result;
    }
    if (programConfig.surfaceMemoryReport && m_decodeDevice) {
        SurfaceMemoryReport();
    }

    const VkVideoCodecOperationFlagBitsKHR codec = m_videoStreamDemuxer->GetVideoCodec();
    const uint32_t profileIdc = m_videoStreamDemuxer->GetProfileIdc();
    if (codec == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR &&
        profileIdc == STD_VIDEO_H265_PROFILE_IDC_INVALID) {
        LOG_S_INFO << "The HEVC stream profile has no Vulkan StdVideo profile." << std::endl;
        return VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR;
    }

    const VkVideoChromaSubsamplingFlagsKHR chromaSubsampling = m_videoStreamDemuxer->GetChromaSubsampling();
    // Use Main for parser alignment when the demuxer cannot describe SCC chroma.
    // StartVideoSequence queries the actual profile and format from the SPS.
    const bool useMainForAlignment = codec == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR &&
                                     profileIdc == STD_VIDEO_H265_PROFILE_IDC_SCC_EXTENSIONS &&
                                     chromaSubsampling == VK_VIDEO_CHROMA_SUBSAMPLING_INVALID_KHR;
    VkVideoCoreProfile videoProfile = useMainForAlignment
        ? VkVideoCoreProfile(codec, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
                             VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
                             STD_VIDEO_H265_PROFILE_IDC_MAIN)
        : VkVideoCoreProfile(codec, chromaSubsampling, m_videoStreamDemuxer->GetLumaBitDepth(),
                             m_videoStreamDemuxer->GetChromaBitDepth(), profileIdc);

    if (!VulkanVideoCapabilities::IsCodecTypeSupported(vkDevCtx,
                                                       vkDevCtx->GetVideoDecodeQueueFamilyIdx(),
                                                       m_videoStreamDemuxer->GetVideoCodec())) {
        LOG_S_INFO << "*** The video codec " << VkVideoCoreProfile::CodecToName(m_videoStreamDemuxer->GetVideoCodec()) << " is not supported! ***" << std::endl;
        // A codec this device does not implement is a legitimate runtime answer,
        // not a programming error -- report it and let the caller exit cleanly.
        return VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR;
    }

    VkVideoCapabilitiesKHR videoCapabilities;
    VkVideoDecodeCapabilitiesKHR videoDecodeCapabilities;
    result = VulkanVideoCapabilities::GetVideoDecodeCapabilities(m_vkDevCtx, videoProfile,
                                                                 videoCapabilities,
                                                                 videoDecodeCapabilities);

    if (result != VK_SUCCESS) {
        if (codec == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR &&
            profileIdc == STD_VIDEO_H265_PROFILE_IDC_SCC_EXTENSIONS) {
            return result;
        }

        // The demuxer's profile is a guess made before the parser reads the stream's sequence,
        // and the demuxer can guess wrong: an unknown profile, or a pixel format the stream does
        // not have. These capabilities only give the parser its bitstream buffer alignments,
        // and the decoder checks the sequence the parser reads before it creates a session, so
        // the codec's base profile (8-bit 4:2:0) gives the alignments instead, and the stream's
        // own sequence decides whether it decodes. A sequence the device does not decode (VP9
        // Profile 3, H.264 4:4:4, ...) is refused there, with the driver's result.
        VkVideoCoreProfile baseProfile ({
            codec,
            VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
            VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
            VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR,
            BaseDecodeProfileIdc(codec)
        });
        const VkResult baseResult = VulkanVideoCapabilities::GetVideoDecodeCapabilities(m_vkDevCtx, baseProfile,
                                                                                     videoCapabilities,
                                                                                     videoDecodeCapabilities);
        if (baseResult != VK_SUCCESS) {
            // Hand the driver's rejection back verbatim instead of asserting -- an assert() aborts
            // the debug build on a legitimate input and vanishes under NDEBUG, leaving execution
            // to continue into a decoder that was never initialized.
            LOG_S_ERROR << "*** Could not get Video Capabilities :" << result << " ***" << std::endl;
            return result;
        }
        LOG_S_WARN << "*** The demuxer's profile is not supported (" << result << "); the "
                  << VkVideoCoreProfile::CodecToName(codec)
                  << " base profile gives the bitstream alignments, and the stream's sequence decides ***"
                  << std::endl;
    }

    const uint32_t defaultMinBufferSize = 2 * 1024 * 1024; // 2MB
    result = CreateParser(nullptr,
                          m_videoStreamDemuxer->GetVideoCodec(),
                          defaultMinBufferSize,
                          (uint32_t)videoCapabilities.minBitstreamBufferOffsetAlignment,
                          (uint32_t)videoCapabilities.minBitstreamBufferSizeAlignment);
    assert(result == VK_SUCCESS);
    if (result != VK_SUCCESS) {
        LOG_ERROR("CreateParser() result: 0x%x\n", result);
        return result;
    }
    // With the packets recorded, the decode context's calls are recorded too.
    vk::video::packet::WrapRecordedContext(m_packetRecorder, m_decodeContext);

    m_loopCount = loopCount;
    m_startFrame = startFrame;
    m_maxFrameCount = maxFrameCount;

    // Initialize threaded dump pool if file output is enabled
    if (!!m_frameToFile && m_vkVideoFrameBuffer) {
        VkVideoDumpPoolTestOptions dumpTestOptions;
        dumpTestOptions.releaseDelayUs = programConfig.dumpTestReleaseDelayUs;
        dumpTestOptions.failWaitDisplayOrder = programConfig.dumpTestFailWaitDisplayOrder;
        dumpTestOptions.flushDelayUs = programConfig.dumpTestFlushDelayUs;
        dumpTestOptions.stopReleaseDisplayOrder = programConfig.dumpTestStopReleaseDisplayOrder;
        result = m_dumpPool.init(m_vkDevCtx, *m_vkDevCtx, 4 /* writerThreads */, dumpTestOptions);
        if (result == VK_SUCCESS) {
            // Register the dump pool's own TL semaphore as an external consumer
            // so QueuePictureForDecode waits for the dump to release each frame
            // before reusing the slot. This is the same pattern used by
            // cross-process presenters in TRV.
            VkSemaphore dumpReleaseSem = m_dumpPool.getReleaseSemaphore();
            if (dumpReleaseSem != VK_NULL_HANDLE) {
                m_vkVideoFrameBuffer->AddExternalConsumer(
                    dumpReleaseSem, DecodeFrameBufferIf::SEM_SYNC_TYPE_IDX_DISPLAY);
            }
        }
    }

    return VK_SUCCESS;
}

VkResult VulkanVideoProcessor::Create(const DecoderConfig& settings, const VulkanDeviceContext* vkDevCtx,
                                      VkSharedBaseObj<VulkanVideoProcessor>& vulkanVideoProcessor)
{
    VkSharedBaseObj<VulkanVideoProcessor> videoProcessor(new VulkanVideoProcessor(settings, vkDevCtx));

    if (videoProcessor) {
        vulkanVideoProcessor = videoProcessor;
        return VK_SUCCESS;
    }
    return VK_ERROR_OUT_OF_HOST_MEMORY;
}

VkVideoProfileInfoKHR VulkanVideoProcessor::GetVkProfile() const
{
    VkVideoProfileInfoKHR videoProfile {VK_STRUCTURE_TYPE_VIDEO_PROFILE_INFO_KHR, NULL,
                                        m_videoStreamDemuxer->GetVideoCodec(),
                                        m_videoStreamDemuxer->GetChromaSubsampling(),
                                        m_videoStreamDemuxer->GetLumaBitDepth(),
                                        m_videoStreamDemuxer->GetChromaBitDepth()};

    return videoProfile;
}

uint32_t VulkanVideoProcessor::GetProfileIdc() const
{
    return m_videoStreamDemuxer->GetProfileIdc();
}

VkFormat VulkanVideoProcessor::GetFrameImageFormat()  const
{
    VkFormat frameImageFormat = VK_FORMAT_UNDEFINED;
    if (m_videoStreamDemuxer) {
        // This seeds the display path (the swapchain's test image and the initial
        // VkSamplerYcbcrConversion), so it must name the format the decoder will
        // actually produce -- the CHROMA GEOMETRY as much as the depth. Deriving it
        // from bit depth alone names a 4:2:0 format for every stream and hands the
        // sampler the wrong geometry for all 4:2:2 and 4:4:4 content.
        //
        // Semi-planar is what the driver currently advertises as its decode output for
        // 4:2:0, 4:2:2 and 4:4:4 alike at 8, 10 and 12 bits
        // (nvVkVideoPhysicalDevice.cpp outputFormats* tables), mirroring NVDEC's
        // P016BL / P216BL / Y16_U16V16_444BL render targets.
        frameImageFormat = VkVideoCoreProfile::CodecGetVkFormat(
                (VkVideoChromaSubsamplingFlagBitsKHR)m_videoStreamDemuxer->GetChromaSubsampling(),
                (VkVideoComponentBitDepthFlagBitsKHR)m_videoStreamDemuxer->GetLumaBitDepth(),
                VkVideoCoreProfile::PLANE_LAYOUT_SEMIPLANAR_2);
        assert(frameImageFormat != VK_FORMAT_UNDEFINED);
    }

    return frameImageFormat;
}

VkExtent3D VulkanVideoProcessor::GetVideoExtent() const
{
    VkExtent3D extent { (uint32_t)m_videoStreamDemuxer->GetWidth(),
                        (uint32_t)m_videoStreamDemuxer->GetHeight(),
                        (uint32_t)1
                      };
    return extent;
}

int32_t VulkanVideoProcessor::GetWidth() const
{
    return m_videoStreamDemuxer->GetWidth();
}

int32_t VulkanVideoProcessor::GetHeight()  const
{
    return m_videoStreamDemuxer->GetHeight();
}

int32_t VulkanVideoProcessor::GetBitDepth()  const
{
    return m_videoStreamDemuxer->GetBitDepth();
}

void VulkanVideoProcessor::FlushAsyncFrameWrites()
{
    if (m_dumpPool.isInitialized()) {
        m_dumpPool.flush();
    }
}

void VulkanVideoProcessor::Deinit()
{
    // Flush and shutdown the dump pool before destroying the decoder
    if (m_dumpPool.isInitialized()) {
        m_dumpPool.flush();
        m_dumpPool.shutdown();
        if (m_dumpPool.getReleaseOrderErrors() != 0) {
            LOG_ERROR("%llu output frame releases were out of display order\n",
                    (unsigned long long)m_dumpPool.getReleaseOrderErrors());
        }
        if (m_dumpPool.getDisplayOrderGaps() != 0) {
            LOG_ERROR("%llu runs of display orders were never queued for writing\n",
                    (unsigned long long)m_dumpPool.getDisplayOrderGaps());
        }
        if (m_dumpPool.getFramesLate() != 0) {
            LOG_ERROR("%llu output frames were queued after their turn and not written\n",
                    (unsigned long long)m_dumpPool.getFramesLate());
        }
    }

    m_vkParser = nullptr;
    if (m_settings.decodeSurfaceStatus && m_decodeDevice) {
        ReportSurfaceStatusSummary();
    }
    if (m_contextMode && (m_settings.contextForceRecreateAt >= 0)) {
        printf("ContextForceRecreate: %llu pictures submitted, %llu refused\n", (unsigned long long)m_contextSubmitted,
               (unsigned long long)m_contextRefused);
    }
    StopSurfaceReader();
    if (m_settings.contextDestroyCheck && m_contextExplicit && m_decodeDevice) {
        ContextDestroyCheck();
    }
    DeinitializeContextMode();
    m_decodeContext = nullptr;
    m_vkVideoFrameBuffer = nullptr;
    m_vkVideoDecoder = nullptr;
    m_decodeDevice = nullptr;
    m_videoStreamDemuxer = nullptr;
}

void VulkanVideoProcessor::DumpVideoFormat(const VkParserDetectedVideoFormat* videoFormat, bool dumpData)
{
    if (dumpData) {
        LOG_S_INFO << "Display Area : " << std::endl
                  << "\tLeft : " << videoFormat->display_area.left << std::endl
                  << "\tRight : " << videoFormat->display_area.right << std::endl
                  << "\tTop : " << videoFormat->display_area.top << std::endl
                  << "\tBottom : " << videoFormat->display_area.bottom << std::endl;
    }

    if (dumpData) {
        LOG_S_INFO << "Geometry  : " << std::endl
                  << "\tCoded Width : " << videoFormat->coded_width << std::endl
                  << "\tDisplayed Width : " << videoFormat->display_area.right - videoFormat->display_area.left << std::endl
                  << "\tCoded Height : " << videoFormat->coded_height << std::endl
                  << "\tDisplayed Height : " << videoFormat->display_area.bottom - videoFormat->display_area.top << std::endl;
    }

    const char* pCodec = VkVideoCoreProfile::CodecToName(videoFormat->codec);
    if (dumpData) {
        LOG_S_INFO << "Codec : " << pCodec << std::endl;
    }

    /* These below token numbers are based on "chroma_format_idc" from the spec. */
    /* Also, mind the separate_colour_plane_flag, as well. */
    static const char* nvVideoChromaFormat[] = {
        nullptr,
        "Monochrome",
        "420",
        nullptr,
        "422",
        nullptr,
        nullptr,
        nullptr,
        "444",
    };
    assert(videoFormat->chromaSubsampling < sizeof(nvVideoChromaFormat)/sizeof(nvVideoChromaFormat[0]));
    assert(nvVideoChromaFormat[videoFormat->chromaSubsampling] != nullptr);
    const char* pVideoChromaFormat = nvVideoChromaFormat[videoFormat->chromaSubsampling];
    if (dumpData) {
        LOG_S_INFO << "VideoChromaFormat : " << pVideoChromaFormat << std::endl;
    }

    static const char* VideoFormat[] = {
        // Definitions for video_format

        "Component",
        "PAL",
        "NTSC",
        "SECAM",
        "MAC",
        "Unspecified",
        "Reserved6",
        "Reserved7",
    };
    assert(videoFormat->video_signal_description.video_format < sizeof(VideoFormat)/sizeof(VideoFormat[0]));
    const char* pVideoFormat = VideoFormat[videoFormat->video_signal_description.video_format];
    if (dumpData) {
        LOG_S_INFO << "VideoFormat : " << pVideoFormat << std::endl;
    }

    const char* ColorPrimaries[] = {
        // Definitions for color_primaries

        "Forbidden",
        "BT709",
        "Unspecified",
        "Reserved",
        "BT470M",
        "BT470BG",
        "SMPTE170M",
        "SMPTE240M",
        "GenericFilm",
        "BT2020",
    };
    const char* pColorPrimaries = (videoFormat->video_signal_description.color_primaries < sizeof(ColorPrimaries)/sizeof(ColorPrimaries[0]))
        ? ColorPrimaries[videoFormat->video_signal_description.color_primaries]
        : "Unknown";
    if (dumpData) {
        LOG_S_INFO << "ColorPrimaries : " << pColorPrimaries << std::endl;
    }

    const char* TransferCharacteristics[] = {
        "Forbidden",
        "BT709",
        "Unspecified",
        "Reserved",
        "BT470M",
        "BT470BG",
        "SMPTE170M",
        "SMPTE240M",
        "Linear",
        "Log100",
        "Log316",
        "IEC61966_2_4",
        "BT1361",
        "IEC61966_2_1",
        "BT2020",
        "BT2020_2",
        "ST2084",
        "ST428_1",
    };
    const char* pTransferCharacteristics = (videoFormat->video_signal_description.transfer_characteristics < sizeof(TransferCharacteristics)/sizeof(TransferCharacteristics[0]))
        ? TransferCharacteristics[videoFormat->video_signal_description.transfer_characteristics]
        : "Unknown";
    if (dumpData) {
        LOG_S_INFO << "TransferCharacteristics : " << pTransferCharacteristics << std::endl;
    }

    const char* MatrixCoefficients[] = {
        "Forbidden",
        "BT709",
        "Unspecified",
        "Reserved",
        "FCC",
        "BT470BG",
        "SMPTE170M",
        "SMPTE240M",
        "YCgCo",
        "BT2020_NCL",
        "BT2020_CL",
    };
    const char* pMatrixCoefficients = (videoFormat->video_signal_description.matrix_coefficients < sizeof(MatrixCoefficients)/sizeof(MatrixCoefficients[0]))
        ? MatrixCoefficients[videoFormat->video_signal_description.matrix_coefficients]
        : "Unknown";
    if (dumpData) {
        LOG_S_INFO << "MatrixCoefficients : " << pMatrixCoefficients << std::endl;
    }
}

size_t VulkanVideoProcessor::OutputFrameToFile(VulkanDecodedFrame* pFrame)
{
    if (!m_frameToFile) {
        return (size_t)-1;
    }

    const VkParserDetectedVideoFormat* pVideoFormat = m_vkVideoDecoder->GetVideoFormatInfo();
    if (pVideoFormat && pVideoFormat->frame_rate.numerator != 0 && pVideoFormat->frame_rate.denominator != 0) {
        m_frameToFile->SetFrameRate(pVideoFormat->frame_rate.numerator, pVideoFormat->frame_rate.denominator);
    }

    // If the dump pool is initialized, queue async — return immediately
    if (m_dumpPool.isInitialized()) {

        // Test: leave this display order out of the writes.
        if ((m_settings.dumpTestSkipDisplayOrder >= 0) &&
            ((int64_t)pFrame->displayOrder == m_settings.dumpTestSkipDisplayOrder)) {
            return 0;
        }

        VkVideoDumpFrame dumpFrame;
        dumpFrame.pictureIndex = pFrame->pictureIndex;
        dumpFrame.displayOrder = pFrame->displayOrder;
        dumpFrame.decodeOrder = pFrame->decodeOrder;
        dumpFrame.displayWidth = pFrame->displayWidth;
        dumpFrame.displayHeight = pFrame->displayHeight;
        dumpFrame.forwardSemaphore = pFrame->frameCompleteSemaphore;
        dumpFrame.forwardWaitValue = pFrame->frameCompleteDoneSemValue;
        dumpFrame.releaseSemaphore = m_dumpPool.getReleaseSemaphore();
        dumpFrame.releaseSignalValue = DecodeFrameBufferIf::GetSemaphoreValue(
            DecodeFrameBufferIf::SEM_SYNC_TYPE_IDX_DISPLAY, pFrame->displayOrder);
        dumpFrame.frameCompleteFence = pFrame->frameCompleteFence;
        dumpFrame.queryPool = pFrame->queryPool;
        dumpFrame.startQueryId = pFrame->startQueryId;

        // NOTE: Do NOT set pFrame->hasConsummerSignalSemaphore here.
        // The dump pool uses its own dedicated release TL semaphore registered
        // via AddExternalConsumer(), which is waited on in QueuePictureForDecode's
        // external consumer loop (lines 444-456). Setting hasConsummerSignalSemaphore
        // would make the decode submit also wait on the shared consumerCompleteSemaphore,
        // which nobody signals in the dump-only (--noPresent) path, causing deadlock.

        // Capture what the worker thread needs for writing
        // Use shared_ptr to VkVideoFrameOutput + VulkanDeviceContext
        VkSharedBaseObj<VkVideoFrameOutput> frameToFile = m_frameToFile;
        const VulkanDeviceContext* vkDevCtx = m_vkDevCtx;

        // The write callback captures the frame data needed by OutputFrame.
        // We make a copy of the VulkanDecodedFrame so the worker thread has
        // its own data independent of the main thread's frame slot.
        VulkanDecodedFrame frameCopy = *pFrame;
        // Clear sync primitives on the copy — the pool worker already waited
        // on the forward TL semaphore and will signal the release semaphore.
        frameCopy.frameCompleteSemaphore = VK_NULL_HANDLE;
        frameCopy.frameCompleteDoneSemValue = 0;
        frameCopy.consumerCompleteSemaphore = VK_NULL_HANDLE;
        frameCopy.frameConsumerDoneSemValue = 0;
        frameCopy.frameCompleteFence = VK_NULL_HANDLE;

        dumpFrame.writeCallback = [frameToFile, vkDevCtx, frameCopy](const VkVideoDumpFrame&) mutable -> int64_t {
            return (int64_t)frameToFile->OutputFrame(&frameCopy, vkDevCtx);
        };

        m_dumpPool.queueFrame(std::move(dumpFrame));
        return 0; // Non-blocking, return immediately
    }

    // Fallback: synchronous output (no dump pool)
    return m_frameToFile->OutputFrame(pFrame, m_vkDevCtx);
}

uint32_t VulkanVideoProcessor::Restart(int64_t& bitstreamOffset)
{
    m_videoStreamDemuxer->Rewind();
    m_videoFrameNum = 0;
    m_currentBitstreamOffset = 0;
    bitstreamOffset = m_currentBitstreamOffset;
    return m_videoFrameNum;
}

bool VulkanVideoProcessor::StreamCompleted()
{
    if (--m_loopCount > 0) {
        LOG_S_INFO << "Restarting video stream with loop number " << (m_loopCount + 1) << std::endl;
        // Reload the file stream
        int64_t bitstreamOffset = 0;
        Restart(bitstreamOffset);
        return false;
    } else {
#if !defined(VK_VIDEO_NO_STDOUT_INFO)
        LOG_S_INFO << "End of Video Stream with status  " << VK_SUCCESS << std::endl;
#endif
        const uint64_t refusedUnits = m_vkParser ? m_vkParser->GetRefusedUnitCount() : 0;
        if (refusedUnits > 0) {
            // The parser drops a unit it refuses and carries on, so the stream ends normally.
            LOG_S_ERROR << "Parser: refused " << refusedUnits << " units of the stream" << std::endl;
        }
        const uint64_t unsupportedPictures = GetUnsupportedPictureCount();
        if (unsupportedPictures > 0) {
            LOG_S_ERROR << "Parser: dropped " << unsupportedPictures
                      << " pictures that use a coding tool the decoder does not support" << std::endl;
        }
        return true;
    }
}

int32_t VulkanVideoProcessor::ParserProcessNextDataChunk()
{
    if (m_videoStreamsCompleted) {
        return -1;
    }

    int32_t retValue = 0;
    int64_t bitstreamChunkSize = 0;
    size_t  bitstreamBytesConsumed = 0;
    const uint8_t* pBitstreamData = nullptr;
    bool requiresPartialParsing = false;
    if (m_usesFramePreparser || m_usesStreamDemuxer) {
        bitstreamChunkSize = m_videoStreamDemuxer->DemuxFrame(&pBitstreamData);
        assert(bitstreamBytesConsumed <= (size_t)std::numeric_limits<int32_t>::max());
        retValue = (int32_t)bitstreamChunkSize;
    } else {
        bitstreamChunkSize = m_videoStreamDemuxer->ReadBitstreamData(&pBitstreamData, m_currentBitstreamOffset);
        requiresPartialParsing = true;
    }
    const bool bitstreamHasMoreData = ((bitstreamChunkSize > 0) && (pBitstreamData != nullptr));
    if (bitstreamHasMoreData) {
        assert((uint64_t)bitstreamChunkSize < (uint64_t)std::numeric_limits<size_t>::max());
        VkResult parserStatus = ParseVideoStreamData(pBitstreamData, (size_t)bitstreamChunkSize,
                                                     &bitstreamBytesConsumed,
                                                     requiresPartialParsing);
        if (parserStatus != VK_SUCCESS) {
            m_videoStreamsCompleted = true;
            // The parser stops when the decoder refuses a sequence, and only the decoder knows why.
            const VkResult sequenceResult = m_vkVideoDecoder->GetVideoSequenceResult();
            m_streamResult = (sequenceResult != VK_SUCCESS) ? sequenceResult : parserStatus;
            LOG_S_ERROR << "Parser: end of Video Stream with status  " << parserStatus << std::endl;
            retValue = -1;
        } else {
            retValue = (int32_t)bitstreamBytesConsumed;
        }
        assert(bitstreamBytesConsumed <= (size_t)std::numeric_limits<int32_t>::max());
        m_currentBitstreamOffset += bitstreamBytesConsumed;
    } else {
        // Call the parser one last time with zero buffer to flush the display queue.
        ParseVideoStreamData(nullptr, 0, &bitstreamBytesConsumed, requiresPartialParsing);
        if (m_decodeContext) {
            m_decodeContext->Flush();
        }
        m_videoStreamsCompleted = StreamCompleted();
        retValue = 0;
    }

    return retValue;
}

int32_t VulkanVideoProcessor::GetNextFrame(VulkanDecodedFrame* pFrame, bool* endOfStream)
{
    // The below call to DequeueDecodedPicture allows returning the next frame without parsing of the stream.
    // Parsing is only done when there are no more frames in the queue.
    auto dequeue = [this](VulkanDecodedFrame* pDequeued) {
        return m_contextMode ? DequeueContextFrame(pDequeued) : m_vkVideoFrameBuffer->DequeueDecodedPicture(pDequeued);
    };
    int32_t framesInQueue = dequeue(pFrame);

    // Loop until a frame (or more) is parsed and added to the queue.
    while ((framesInQueue == 0) && !m_videoStreamsCompleted) {

        ParserProcessNextDataChunk();

        framesInQueue = dequeue(pFrame);
    }

    if (framesInQueue) {

        if (m_videoFrameNum == 0) {
#if !defined(VK_VIDEO_NO_STDOUT_INFO)
            DumpVideoFormat(m_vkVideoDecoder->GetVideoFormatInfo(), true);
#endif
        }

        if (m_frameToFile) {
            OutputFrameToFile(pFrame);
        }

        m_videoFrameNum++;
    }

    if ((m_maxFrameCount != -1) && (m_videoFrameNum >= (uint32_t)m_maxFrameCount)) {
        // Tell the FrameProcessor we're done after this frame is drawn.
#if !defined(VK_VIDEO_NO_STDOUT_INFO)
        LOG_S_INFO << "Number of video frames " << m_videoFrameNum
                  << " of max frame number " << m_maxFrameCount << std::endl;
#endif
        m_videoStreamsCompleted = StreamCompleted();
        *endOfStream = m_videoStreamsCompleted;
        return -1;
    }

    *endOfStream = m_videoStreamsCompleted;

    if ((framesInQueue == 0) && m_videoStreamsCompleted) {
        return -1;
    }

    return 1;
}

int32_t VulkanVideoProcessor::ReleaseFrame(VulkanDecodedFrame* pDisplayedFrame)
{
    if (m_contextMode) {
        return ReleaseContextFrame(pDisplayedFrame);
    }
    if (pDisplayedFrame->pictureIndex != -1) {
        DecodedFrameRelease decodedFramesRelease = { pDisplayedFrame->pictureIndex };
        DecodedFrameRelease* decodedFramesReleasePtr = &decodedFramesRelease;

        pDisplayedFrame->pictureIndex = -1;

        decodedFramesRelease.decodeOrder = pDisplayedFrame->decodeOrder;
        decodedFramesRelease.displayOrder = pDisplayedFrame->displayOrder;

        decodedFramesRelease.hasConsummerSignalFence = pDisplayedFrame->hasConsummerSignalFence;
        decodedFramesRelease.hasConsummerSignalSemaphore = pDisplayedFrame->hasConsummerSignalSemaphore;
        decodedFramesRelease.timestamp = 0;

        return m_vkVideoFrameBuffer->ReleaseDisplayedPicture(&decodedFramesReleasePtr, 1);
    }

    return -1;
}

// The parser's messages. The parser is created with log level 0, at which it reports its errors only.
static void ParserLog(const char* format, ...)
{
    char message[1024];
    va_list argptr;
    va_start(argptr, format);
    vsnprintf(message, sizeof(message), format, argptr);
    va_end(argptr);
    LOG_ERROR("%s", message);
}

VkResult VulkanVideoProcessor::CreateParser(const char*,
                                            VkVideoCodecOperationFlagBitsKHR vkCodecType,
                                            uint32_t defaultMinBufferSize,
                                            uint32_t bufferOffsetAlignment,
                                            uint32_t bufferSizeAlignment)
{
    static const VkExtensionProperties h264StdExtensionVersion = { VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_EXTENSION_NAME, VK_STD_VULKAN_VIDEO_CODEC_H264_DECODE_SPEC_VERSION };
    static const VkExtensionProperties h265StdExtensionVersion = { VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_EXTENSION_NAME, VK_STD_VULKAN_VIDEO_CODEC_H265_DECODE_SPEC_VERSION };
    static const VkExtensionProperties av1StdExtensionVersion = { VK_STD_VULKAN_VIDEO_CODEC_AV1_DECODE_EXTENSION_NAME, VK_STD_VULKAN_VIDEO_CODEC_AV1_DECODE_SPEC_VERSION };
    static const VkExtensionProperties vp9StdExtensionVersion = { VK_STD_VULKAN_VIDEO_CODEC_VP9_DECODE_EXTENSION_NAME, VK_STD_VULKAN_VIDEO_CODEC_VP9_DECODE_SPEC_VERSION };

    const VkExtensionProperties* pStdExtensionVersion = NULL;
    if (vkCodecType == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
        pStdExtensionVersion = &h264StdExtensionVersion;
    } else if (vkCodecType == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
        pStdExtensionVersion = &h265StdExtensionVersion;
    } else if (vkCodecType == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
        pStdExtensionVersion = &av1StdExtensionVersion;
    } else if (vkCodecType == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) {
        pStdExtensionVersion = &vp9StdExtensionVersion;
    } else {
        assert(!"Unsupported Codec Type");
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }

    // A packet record takes the parser's place.
    if (!m_settings.packetReplayFileName.empty()) {
        std::string error;
        const VkResult result = vk::video::packet::CreatePacketReplayParser(m_settings.packetReplayFileName.c_str(), vkCodecType,
                                                                            this, m_vkParser, error);
        if (result != VK_SUCCESS) {
            LOG_ERROR("Cannot replay %s: %s\n", m_settings.packetReplayFileName.c_str(), error.c_str());
        }
        return result;
    }

    // The packet recorder sits between the parser and this handler and passes every item through.
    vk::video::dec::IParserItemHandler* handler = this;
    if (!m_settings.packetTraceFileName.empty() || !m_settings.packetRecordFileName.empty()) {
        vk::video::packet::PacketRecorderCreateInfo recorderInfo;
        recorderInfo.codec = vkCodecType;
        recorderInfo.tracePath = m_settings.packetTraceFileName.empty() ? nullptr : m_settings.packetTraceFileName.c_str();
        recorderInfo.recordPath = m_settings.packetRecordFileName.empty() ? nullptr : m_settings.packetRecordFileName.c_str();
        std::string error;
        const VkResult result = vk::video::packet::CreatePacketRecorder(recorderInfo, handler, m_packetRecorder, error);
        if (result != VK_SUCCESS) {
            LOG_ERROR("Cannot record the packets: %s\n", error.c_str());
            return result;
        }
    }

    vk::video::dec::PacketParserCreateInfo createInfo;
    createInfo.codec = vkCodecType;
    createInfo.pStdExtensionVersion = pStdExtensionVersion;
    createInfo.pHandler = handler;
    createInfo.pLogFunc = &ParserLog;
    createInfo.defaultMinBufferSize = defaultMinBufferSize;
    createInfo.bufferOffsetAlignment = bufferOffsetAlignment;
    createInfo.bufferSizeAlignment = bufferSizeAlignment;
    createInfo.clockRate = 0; // 10 MHz
    createInfo.inlineSessionParameters = (m_settings.inlineSessionParameters != 0);
    const VkResult result = CreateVulkanVideoPacketParser(createInfo, m_vkParser);
    if (result == VK_SUCCESS) {
        vk::video::packet::WrapRecordedParser(m_packetRecorder, m_vkParser);
    }
    return result;
}

VkResult VulkanVideoProcessor::HandleItem(const vk::video::dec::ParserItem& item, vk::video::dec::ParserItemResult* pResult)
{
    switch (item.type) {
    case vk::video::dec::ParserItemType::Sequence: {
        const VkResult result = m_contextMode ? ConfigureContext(*item.pFormat, &pResult->configure)
                                              : m_decodeContext->Configure(*item.pFormat, &pResult->configure);
        if ((result == VK_SUCCESS) && m_contextMode) {
            // Each decoded film-grain picture keeps a second picture, its output, while it can be shown.
            // The parser takes picture indices below the count the player answers.
            const uint32_t pictures = pResult->configure.pictureCount * (item.pFormat->filmGrain ? 2u : 1u);
            m_contextPictureCount = std::max(m_contextPictureCount, std::min<uint32_t>(pictures, VulkanVideoFrameBuffer::maxImages));
            pResult->configure.pictureCount = m_contextPictureCount;
        }
        return result;
    }
    case vk::video::dec::ParserItemType::ParameterSet:
        return m_vkVideoDecoder->UpdatePictureParameters(*item.pParameterSet, *item.pParameterSetClient)
                   ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
    case vk::video::dec::ParserItemType::Picture: {
        const VkResult result = m_contextMode ? SubmitContextPicture(*item.pPacket, &pResult->submit)
                                              : m_decodeContext->SubmitPicture(*item.pPacket, &pResult->submit);
        // A context reports its surfaces as it submits them.
        if ((result == VK_SUCCESS) && !m_contextMode && m_settings.decodeSurfaceStatus && m_decodeDevice) {
            ReportSurfaceStatus(pResult->submit);
        }
        return result;
    }
    case vk::video::dec::ParserItemType::Output: {
        if (m_contextMode) {
            return QueueContextOutput(item.surface, item.timestamp);
        }
        VulkanVideoDisplayPictureInfo displayInfo = VulkanVideoDisplayPictureInfo();
        displayInfo.timestamp = item.timestamp;
        const int32_t picIdx = static_cast<int32_t>(item.surface);
        return (m_vkVideoFrameBuffer->QueueDecodedPictureForDisplay(static_cast<int8_t>(picIdx), &displayInfo) == picIdx)
                   ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED;
    }
    }
    return VK_ERROR_FEATURE_NOT_PRESENT;
}

vkPicBuffBase* VulkanVideoProcessor::AcquirePicture()
{
    if (!m_contextMode) {
        return m_vkVideoFrameBuffer->ReservePictureBuffer();
    }
    // The free picture decoded longest ago, as the frame buffer chooses.
    vkPicBuffBase* found = nullptr;
    for (uint32_t i = 0; i < m_contextPictureCount; i++) {
        vkPicBuffBase& picture = m_contextPictures[i];
        if (picture.IsAvailable() && ((found == nullptr) || (picture.m_decodeOrder < found->m_decodeOrder))) {
            found = &picture;
            found->m_picIdx = static_cast<int32_t>(i);
        }
    }
    if (found != nullptr) {
        found->Reset();
        found->AddRef();
        // Its earlier picture can be shown no more: the film-grain output that picture kept goes.
        const auto earlier = m_contextDecoded.find(static_cast<uint32_t>(found->m_picIdx));
        if (earlier != m_contextDecoded.end()) {
            if (earlier->second.shownPicture != earlier->first) {
                ReleaseContextPicture(earlier->second.shownPicture);
            }
            m_contextDecoded.erase(earlier);
        }
    }
    return found;
}

VkDeviceSize VulkanVideoProcessor::AcquireBitstreamBuffer(VkDeviceSize size, VkDeviceSize minBitstreamBufferOffsetAlignment,
                                                          VkDeviceSize minBitstreamBufferSizeAlignment,
                                                          const uint8_t* pInitializeBufferMemory,
                                                          VkDeviceSize initializeBufferMemorySize,
                                                          VkSharedBaseObj<VulkanBitstreamBuffer>& bitstreamBuffer)
{
    return m_vkVideoDecoder->GetBitstreamBuffer(size, minBitstreamBufferOffsetAlignment, minBitstreamBufferSizeAlignment,
                                                pInitializeBufferMemory, initializeBufferMemorySize, bitstreamBuffer);
}

VkResult VulkanVideoProcessor::ParseVideoStreamData(const uint8_t* pData, size_t size,
                                                    size_t *pnVideoBytes, bool doPartialParsing,
                                                    uint32_t flags, int64_t timestamp) {
    if (!m_vkParser) {
        assert(!"Parser not initialized!");
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    VkParserSourceDataPacket packet = { 0 };
    packet.payload = pData;
    packet.payload_size = size;
    packet.flags = flags;
    if (timestamp) {
        packet.flags |= VK_PARSER_PKT_TIMESTAMP;
    }
    packet.timestamp = timestamp;
    if (!pData || size == 0) {
        packet.flags |= VK_PARSER_PKT_ENDOFSTREAM;
    }

    return m_vkParser->Parse(&packet, pnVideoBytes, doPartialParsing);
}

VkResult VulkanVideoProcessor::InitializeContextMode(int32_t videoQueueIndx)
{
    // The frame output reads each shown surface back with a copy on the copy family: the decode family,
    // or another family where the decode family has no transfers.
    if (m_frameToFile && (m_vkDevCtx->GetVideoDecodeCopyQueueFamilyIdx() < 0)) {
        LOG_ERROR("No queue family copies the decoded surfaces: they cannot be read back\n");
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    m_contextQueueIndx = ((videoQueueIndx >= 0) && (videoQueueIndx < m_vkDevCtx->GetVideoDecodeNumQueues()))
                             ? videoQueueIndx
                             : m_vkDevCtx->GetVideoDecodeDefaultQueueIndex();

    VkResult result = vk::video::dec::VkVideoDecodeDevice::Create(m_vkDevCtx, m_decodeDevice);
    if (result != VK_SUCCESS) {
        return result;
    }
    vk::video::dec::DecodeContextCreateInfo info;
    info.queueIndex = m_contextQueueIndx;
    if (m_contextExplicit && !VulkanVideoCapabilities::GetVideoMaintenance1FeatureSupported(m_vkDevCtx)) {
        // The player's surfaces are made before it knows the stream's profile.
        LOG_ERROR("--decodeSurfaces context-explicit takes VK_KHR_video_maintenance1\n");
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    info.implicitSurfaces = !m_contextExplicit;
    info.implicitSurfaceUsage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    result = m_decodeDevice->CreateContext(info, m_decodeContext);
    if (result != VK_SUCCESS) {
        return result;
    }
    // The player's own queries of the stream's format and its bitstream buffers: the decode device
    // makes its contexts as VkVideoDecoder objects.
    m_vkVideoDecoder = std::static_pointer_cast<VkVideoDecoder>(m_decodeContext);
    // The readback on another family than the decode's reads surfaces shared with it.
    if (m_vkDevCtx->HasSeparateVideoDecodeCopyQueueFamily()) {
        m_vkVideoDecoder->SetSurfaceQueueFamilies({static_cast<uint32_t>(m_vkDevCtx->GetVideoDecodeCopyQueueFamilyIdx())});
    }

    VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = m_vkDevCtx->GetVideoDecodeCopyQueueFamilyIdx();
    result = m_vkDevCtx->CreateCommandPool(*m_vkDevCtx, &poolInfo, nullptr, &m_readbackCommandPool);
    if (result != VK_SUCCESS) {
        return result;
    }
    VkCommandBufferAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocateInfo.commandPool = m_readbackCommandPool;
    allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocateInfo.commandBufferCount = 1;
    result = m_vkDevCtx->AllocateCommandBuffers(*m_vkDevCtx, &allocateInfo, &m_readbackCommandBuffer);
    if (result != VK_SUCCESS) {
        return result;
    }
    // The readback is an access of the surface it reads: the next decode into the surface waits for it.
    result = m_decodeDevice->CreateTimeline(m_readbackTimelineHolder);
    if (result == VK_SUCCESS) {
        m_readbackTimeline = m_readbackTimelineHolder->Semaphore();
    }
    return result;
}

void VulkanVideoProcessor::ReportSurfaceStatus(const vk::video::dec::SubmitResult& submit)
{
    const uint64_t decode = m_statusDecodes++;
    const struct {
        const char* role;
        vk::video::dec::SurfaceId id;
    } written[] = {{"target", submit.target}, {"output", submit.output}};
    for (const auto& surface : written) {
        if (surface.id == vk::video::dec::NoSurface) {
            continue;
        }
        vk::video::dec::SurfaceStatus before;
        const VkResult queried = m_decodeDevice->QuerySurface(surface.id, &before);
        const VkResult waited = m_decodeDevice->WaitSurface(surface.id, 5ULL * 1000 * 1000 * 1000);
        vk::video::dec::SurfaceStatus after;
        const VkResult queriedAfter = m_decodeDevice->QuerySurface(surface.id, &after);
        const bool mismatch = (queried != VK_SUCCESS) || (queriedAfter != VK_SUCCESS) || after.busy ||
                              (waited != after.decodeResult) || (before.busy != (before.decodeResult == VK_NOT_READY));
        if (mismatch) {
            m_statusMismatches++;
        }
        m_statusCounts[static_cast<int32_t>(after.queryStatus)]++;
        printf("SurfaceStatus: decode %llu %s surface %u: before busy %d decodeResult %d queryStatus %d; wait %d; "
               "after busy %d decodeResult %d queryStatus %d timeline %llu%s\n",
               (unsigned long long)decode, surface.role, surface.id, before.busy ? 1 : 0, (int)before.decodeResult,
               (int)before.queryStatus, (int)waited, after.busy ? 1 : 0, (int)after.decodeResult, (int)after.queryStatus,
               (unsigned long long)after.completeTimelineValue, mismatch ? " MISMATCH" : "");
    }
}

void VulkanVideoProcessor::ReportSurfaceStatusSummary()
{
    printf("SurfaceStatus summary: %llu decodes, %llu mismatches; surfaces per query status:",
           (unsigned long long)m_statusDecodes, (unsigned long long)m_statusMismatches);
    for (const auto& count : m_statusCounts) {
        printf(" %d=%llu", count.first, (unsigned long long)count.second);
    }
    printf("\n");
    fflush(stdout);
}

void VulkanVideoProcessor::DeinitializeContextMode()
{
    if (!m_contextMode || (m_vkDevCtx == nullptr)) {
        return;
    }
    if (m_readbackTimeline != VK_NULL_HANDLE) {
        const VkSemaphoreWaitInfo waitInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &m_readbackTimeline,
                                              &m_readbackValue};
        m_vkDevCtx->WaitSemaphores(*m_vkDevCtx, &waitInfo, 10ULL * 1000 * 1000 * 1000);
        m_readbackTimeline = VK_NULL_HANDLE;
        m_readbackTimelineHolder = nullptr;
    }
    if (m_readbackCommandPool != VK_NULL_HANDLE) {
        m_vkDevCtx->DestroyCommandPool(*m_vkDevCtx, m_readbackCommandPool, nullptr);
        m_readbackCommandPool = VK_NULL_HANDLE;
        m_readbackCommandBuffer = VK_NULL_HANDLE;
    }
    m_readbackView = nullptr;
    m_readbackImage = nullptr;
    m_contextDisplayQueue.clear();
    m_contextShown.clear();
    m_contextDecoded.clear();
    for (vkPicBuffBase& picture : m_contextPictures) {
        picture.Reset();
    }
}

void VulkanVideoProcessor::ReleaseContextPicture(uint32_t picture)
{
    if (picture < m_contextPictures.size()) {
        m_contextPictures[picture].Release();
    }
}

// The reader thread: each surface the decode thread hands it is read into a host buffer on the
// compute queue, after the surface's last access, and every second one is written back with the
// bytes read, as an upload. The decode thread waits until the reader has recorded its accesses, not
// until the GPU has done them, so the decodes that follow overlap the reads on the GPU.
struct VulkanVideoProcessor::SurfaceReader {
    const VulkanDeviceContext* vkDevCtx = nullptr;
    VkSharedBaseObj<vk::video::dec::VkVideoDecodeDevice> device;
    VkSharedBaseObj<vk::video::dec::SurfaceTimeline> timeline;
    uint64_t value = 0;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer commandBuffers[2] = {};
    VkSharedBaseObj<VkBufferResource> buffer;
    std::thread thread;
    std::mutex mutex;
    std::condition_variable condition;
    vk::video::dec::SurfaceId pending = vk::video::dec::NoSurface;
    bool stop = false;
    uint64_t reads = 0, uploads = 0, failures = 0, skipped = 0;

    VkResult Submit(VkCommandBuffer commandBuffer, const vk::video::dec::SurfaceAccess& access, uint64_t signalValue) {
        std::vector<VkSemaphoreSubmitInfoKHR> waitInfos;
        for (const vk::video::dec::SurfaceWait& wait : access.waits) {
            VkSemaphoreSubmitInfoKHR waitInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
            waitInfo.semaphore = wait.timeline->Semaphore();
            waitInfo.value = wait.value;
            waitInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
            waitInfos.push_back(waitInfo);
        }
        VkSemaphoreSubmitInfoKHR signalInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
        signalInfo.semaphore = timeline->Semaphore();
        signalInfo.value = signalValue;
        signalInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        VkCommandBufferSubmitInfoKHR commandBufferInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO_KHR};
        commandBufferInfo.commandBuffer = commandBuffer;
        VkSubmitInfo2KHR submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2_KHR};
        submitInfo.waitSemaphoreInfoCount = static_cast<uint32_t>(waitInfos.size());
        submitInfo.pWaitSemaphoreInfos = waitInfos.data();
        submitInfo.commandBufferInfoCount = 1;
        submitInfo.pCommandBufferInfos = &commandBufferInfo;
        submitInfo.signalSemaphoreInfoCount = 1;
        submitInfo.pSignalSemaphoreInfos = &signalInfo;
        return vkDevCtx->MultiThreadedQueueSubmit(VulkanDeviceContext::COMPUTE, 0, 1, &submitInfo, VK_NULL_HANDLE, "Surface reader");
    }

    // One plane copy region per plane of a 4:2:0 surface, packed in the buffer.
    uint32_t Regions(const vk::video::dec::SurfaceAccess& access, VkBufferImageCopy* regions, VkDeviceSize* pSize) const {
        const uint32_t texel = (access.format == VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) ? 1 : 2;
        const VkExtent2D luma = access.codedExtent;
        const VkExtent2D chroma = {(luma.width + 1) / 2, (luma.height + 1) / 2};
        regions[0] = {};
        regions[0].imageSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, access.arrayLayer, 1};
        regions[0].imageExtent = {luma.width, luma.height, 1};
        regions[1] = {};
        // The chroma plane starts at a whole number of its two-component texels (VUID-vkCmdCopyImageToBuffer-srcImage-07976).
        regions[1].bufferOffset = vk::alignedSize(VkDeviceSize(luma.width) * luma.height * texel, VkDeviceSize(4) * texel);
        regions[1].imageSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, access.arrayLayer, 1};
        regions[1].imageExtent = {chroma.width, chroma.height, 1};
        *pSize = regions[1].bufferOffset + VkDeviceSize(chroma.width) * chroma.height * texel * 2;
        return 2;
    }

    void Barrier(VkCommandBuffer commandBuffer, const vk::video::dec::SurfaceAccess& access, VkImageLayout oldLayout,
                 VkImageLayout newLayout, VkAccessFlags2 dstAccess) {
        VkImageMemoryBarrier2KHR barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR};
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        barrier.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR;
        barrier.dstAccessMask = dstAccess;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = access.image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, access.arrayLayer, 1};
        VkDependencyInfoKHR dependencyInfo = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
        dependencyInfo.imageMemoryBarrierCount = 1;
        dependencyInfo.pImageMemoryBarriers = &barrier;
        vkDevCtx->CmdPipelineBarrier2KHR(commandBuffer, &dependencyInfo);
    }

    // Reads the surface into the buffer, waits for the read, CRCs it, and every second time writes it
    // back. Each access is recorded with SetSurfaceAccess before the decode thread goes on.
    void Read(vk::video::dec::SurfaceId id) {
        vk::video::dec::SurfaceAccess access;
        // Both accesses move the surface to a transfer layout: they are writes.
        if ((device->GetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write, &access) != VK_SUCCESS) ||
            ((access.format != VK_FORMAT_G8_B8R8_2PLANE_420_UNORM) &&
             (access.format != VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16) &&
             (access.format != VK_FORMAT_G12X4_B12X4R12X4_2PLANE_420_UNORM_3PACK16) &&
             (access.format != VK_FORMAT_G16_B16R16_2PLANE_420_UNORM))) {
            skipped++;
            return;
        }
        VkBufferImageCopy regions[2];
        VkDeviceSize size = 0;
        const uint32_t regionCount = Regions(access, regions, &size);
        if (!buffer || (buffer->GetMaxSize() < size)) {
            buffer = nullptr;
            if (VkBufferResource::Create(vkDevCtx, VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, size,
                                         buffer) != VK_SUCCESS) {
                failures++;
                return;
            }
        }
        const VkCommandBufferBeginInfo beginInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                                    VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        // The read: the surface goes to TRANSFER_SRC and stays there.
        VkCommandBuffer commandBuffer = commandBuffers[0];
        vkDevCtx->ResetCommandBuffer(commandBuffer, 0);
        vkDevCtx->BeginCommandBuffer(commandBuffer, &beginInfo);
        Barrier(commandBuffer, access, access.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_2_TRANSFER_READ_BIT_KHR);
        vkDevCtx->CmdCopyImageToBuffer(commandBuffer, access.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer->GetBuffer(),
                                       regionCount, regions);
        vkDevCtx->EndCommandBuffer(commandBuffer);
        const uint64_t readValue = ++value;
        if (Submit(commandBuffer, access, readValue) != VK_SUCCESS) {
            failures++;
            return;
        }
        device->SetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, timeline,
                                 readValue);
        reads++;

        const VkSemaphore semaphore = timeline->Semaphore();
        const VkSemaphoreWaitInfo waitInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &semaphore, &readValue};
        if (vkDevCtx->WaitSemaphores(*vkDevCtx, &waitInfo, 10ULL * 1000 * 1000 * 1000) != VK_SUCCESS) {
            failures++;
            return;
        }
        VkDeviceSize offset = 0;
        const uint8_t* bytes = buffer->GetReadOnlyDataPtr(offset, size);
        uint32_t crc = 0;
        if (bytes != nullptr) {
            crc = 0xffffffffu;
            for (VkDeviceSize i = 0; i < size; i++) {
                crc ^= bytes[i];
                for (int b = 0; b < 8; b++) {
                    crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1u)));
                }
            }
            crc = ~crc;
        }
        printf("SurfaceReader: read %llu surface %u %ux%u crc 0x%08x\n", (unsigned long long)reads, id, access.codedExtent.width,
               access.codedExtent.height, crc);
        if ((reads % 2) != 0) {
            return;
        }
        // The upload: the bytes read go back, after the read, and the surface is left in TRANSFER_DST.
        vk::video::dec::SurfaceAccess uploadAccess;
        if (device->GetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write, &uploadAccess) != VK_SUCCESS) {
            failures++;
            return;
        }
        commandBuffer = commandBuffers[1];
        vkDevCtx->ResetCommandBuffer(commandBuffer, 0);
        vkDevCtx->BeginCommandBuffer(commandBuffer, &beginInfo);
        Barrier(commandBuffer, uploadAccess, uploadAccess.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR);
        vkDevCtx->CmdCopyBufferToImage(commandBuffer, buffer->GetBuffer(), uploadAccess.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                       regionCount, regions);
        vkDevCtx->EndCommandBuffer(commandBuffer);
        const uint64_t uploadValue = ++value;
        if (Submit(commandBuffer, uploadAccess, uploadValue) != VK_SUCCESS) {
            failures++;
            return;
        }
        device->SetSurfaceAccess(id, vk::video::dec::SurfaceAccessKind::Write, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, timeline,
                                 uploadValue);
        uploads++;
        // The buffer is read by the upload: the next read waits for it.
        const VkSemaphoreWaitInfo uploadWait = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &semaphore, &uploadValue};
        if (vkDevCtx->WaitSemaphores(*vkDevCtx, &uploadWait, 10ULL * 1000 * 1000 * 1000) != VK_SUCCESS) {
            failures++;
        }
    }

    void Run() {
        std::unique_lock<std::mutex> lock(mutex);
        while (true) {
            condition.wait(lock, [this]() { return stop || (pending != vk::video::dec::NoSurface); });
            if (pending != vk::video::dec::NoSurface) {
                Read(pending);
                pending = vk::video::dec::NoSurface;
                condition.notify_all();
                continue;
            }
            if (stop) {
                return;
            }
        }
    }
};

VkResult VulkanVideoProcessor::StartSurfaceReader()
{
    if (!m_contextExplicit || !m_settings.surfaceSharing || (m_vkDevCtx->GetComputeQueueFamilyIdx() < 0) ||
        (m_vkDevCtx->GetComputeQueue() == VK_NULL_HANDLE)) {
        return VK_ERROR_FEATURE_NOT_PRESENT;
    }
    std::shared_ptr<SurfaceReader> reader = std::make_shared<SurfaceReader>();
    reader->vkDevCtx = m_vkDevCtx;
    reader->device = m_decodeDevice;
    VkResult result = m_decodeDevice->CreateTimeline(reader->timeline);
    VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = static_cast<uint32_t>(m_vkDevCtx->GetComputeQueueFamilyIdx());
    if (result == VK_SUCCESS) {
        result = m_vkDevCtx->CreateCommandPool(*m_vkDevCtx, &poolInfo, nullptr, &reader->pool);
    }
    VkCommandBufferAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocateInfo.commandPool = reader->pool;
    allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocateInfo.commandBufferCount = 2;
    if (result == VK_SUCCESS) {
        result = m_vkDevCtx->AllocateCommandBuffers(*m_vkDevCtx, &allocateInfo, reader->commandBuffers);
    }
    if (result != VK_SUCCESS) {
        if (reader->pool != VK_NULL_HANDLE) {
            m_vkDevCtx->DestroyCommandPool(*m_vkDevCtx, reader->pool, nullptr);
        }
        return result;
    }
    printf("SurfaceReader: compute queue family %d, decode queue family %d\n", m_vkDevCtx->GetComputeQueueFamilyIdx(),
           m_vkDevCtx->GetVideoDecodeQueueFamilyIdx());
    SurfaceReader* const pReader = reader.get();
    reader->thread = std::thread([pReader]() { pReader->Run(); });
    m_surfaceReader = reader;
    return VK_SUCCESS;
}

void VulkanVideoProcessor::ReadSurface(vk::video::dec::SurfaceId id)
{
    std::unique_lock<std::mutex> lock(m_surfaceReader->mutex);
    m_surfaceReader->pending = id;
    m_surfaceReader->condition.notify_all();
    // The reader records its accesses before the next decode is recorded.
    m_surfaceReader->condition.wait(lock, [this]() { return m_surfaceReader->pending == vk::video::dec::NoSurface; });
}

void VulkanVideoProcessor::StopSurfaceReader()
{
    if (!m_surfaceReader) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_surfaceReader->mutex);
        m_surfaceReader->stop = true;
        m_surfaceReader->condition.notify_all();
    }
    m_surfaceReader->thread.join();
    const VkSemaphore semaphore = m_surfaceReader->timeline->Semaphore();
    const VkSemaphoreWaitInfo waitInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &semaphore, &m_surfaceReader->value};
    m_vkDevCtx->WaitSemaphores(*m_vkDevCtx, &waitInfo, 10ULL * 1000 * 1000 * 1000);
    m_vkDevCtx->DestroyCommandPool(*m_vkDevCtx, m_surfaceReader->pool, nullptr);
    printf("SurfaceReader: %llu reads, %llu uploads, %llu failures, %llu skipped\n", (unsigned long long)m_surfaceReader->reads,
           (unsigned long long)m_surfaceReader->uploads, (unsigned long long)m_surfaceReader->failures,
           (unsigned long long)m_surfaceReader->skipped);
    fflush(stdout);
    m_surfaceReader = nullptr;
}

std::vector<uint32_t> VulkanVideoProcessor::SharingQueueFamilies() const
{
    uint32_t count = 0;
    m_vkDevCtx->GetPhysicalDeviceQueueFamilyProperties(m_vkDevCtx->getPhysicalDevice(), &count, nullptr);
    std::vector<VkQueueFamilyProperties> properties(count);
    m_vkDevCtx->GetPhysicalDeviceQueueFamilyProperties(m_vkDevCtx->getPhysicalDevice(), &count, properties.data());
    std::vector<uint32_t> families;
    const VkQueueFlags users = VK_QUEUE_VIDEO_DECODE_BIT_KHR | VK_QUEUE_VIDEO_ENCODE_BIT_KHR | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT;
    for (uint32_t family = 0; family < count; family++) {
        if ((properties[family].queueFlags & users) != 0) {
            families.push_back(family);
        }
    }
    return families;
}

void VulkanVideoProcessor::SurfaceMemoryReport()
{
    // The video formats the device lists for decode profiles and surface usages, and whether each
    // profile keeps references in separate images and writes its output to its DPB picture.
    const struct {
        const char* name;
        VkVideoCodecOperationFlagBitsKHR codec;
        VkVideoComponentBitDepthFlagBitsKHR depth;
        uint32_t profileIdc;
    } profiles[] = {
        {"h264-high", VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, STD_VIDEO_H264_PROFILE_IDC_HIGH},
        {"h265-main", VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, STD_VIDEO_H265_PROFILE_IDC_MAIN},
        {"h265-main10", VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR,
         STD_VIDEO_H265_PROFILE_IDC_MAIN_10},
        {"av1-main", VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, STD_VIDEO_AV1_PROFILE_MAIN},
        {"av1-main10", VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR, STD_VIDEO_AV1_PROFILE_MAIN},
        {"vp9-p0", VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR, STD_VIDEO_VP9_PROFILE_0},
    };
    const VkImageUsageFlags usages[] = {VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR | VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR,
                                        VK_IMAGE_USAGE_VIDEO_DECODE_DST_BIT_KHR, VK_IMAGE_USAGE_VIDEO_DECODE_DPB_BIT_KHR};
    for (const auto& profile : profiles) {
        const VkVideoCoreProfile coreProfile(profile.codec, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR, profile.depth, profile.depth,
                                             profile.profileIdc);
        VkVideoCapabilitiesKHR capabilities;
        VkVideoDecodeCapabilitiesKHR decodeCapabilities;
        if (VulkanVideoCapabilities::GetVideoDecodeCapabilities(m_vkDevCtx, coreProfile, capabilities, decodeCapabilities) != VK_SUCCESS) {
            printf("VideoFormat: %s not decoded\n", profile.name);
            continue;
        }
        printf("VideoFormat: %s capabilities flags 0x%x decode flags 0x%x\n", profile.name, capabilities.flags, decodeCapabilities.flags);
        for (const VkImageUsageFlags usage : usages) {
            VkPhysicalDeviceVideoFormatInfoKHR formatInfo = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR};
            formatInfo.pNext = coreProfile.GetProfileListInfo();
            formatInfo.imageUsage = usage;
            uint32_t count = 0;
            m_vkDevCtx->GetPhysicalDeviceVideoFormatPropertiesKHR(m_vkDevCtx->getPhysicalDevice(), &formatInfo, &count, nullptr);
            std::vector<VkVideoFormatPropertiesKHR> properties(count, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
            m_vkDevCtx->GetPhysicalDeviceVideoFormatPropertiesKHR(m_vkDevCtx->getPhysicalDevice(), &formatInfo, &count,
                                                                  properties.data());
            for (uint32_t i = 0; i < count; i++) {
                printf("VideoFormat: %s usage 0x%x: format %d tiling %d usage 0x%x flags 0x%x\n", profile.name, usage,
                       (int)properties[i].format, (int)properties[i].imageTiling, properties[i].imageUsageFlags,
                       properties[i].imageCreateFlags);
            }
        }
    }

    const std::vector<uint32_t> shared = SharingQueueFamilies();
    std::string familyList;
    for (const uint32_t family : shared) {
        familyList += (familyList.empty() ? "" : ",") + std::to_string(family);
    }
    const struct {
        const char* name;
        VkFormat format;
    } formats[] = {{"NV12", VK_FORMAT_G8_B8R8_2PLANE_420_UNORM}, {"P010", VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16}};
    const VkExtent2D extents[] = {{1920, 1088}, {3840, 2160}};
    for (const auto& format : formats) {
        printf("SurfaceUsage: %s profile-independent 0x%x\n", format.name, m_decodeDevice->GetSurfaceUsage(format.format, nullptr));
    }
    // A profile the device may not decode (H.264 High 4:4:4 Predictive at 10 bits) is an answer for
    // the usage, with nothing printed.
    const VkVideoCoreProfile high444(VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR,
                                     VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR, VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR,
                                     STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE);
    printf("SurfaceUsage: P010 h264 profile_idc 244 10-bit 0x%x\n",
           m_decodeDevice->GetSurfaceUsage(VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16, high444.GetProfileListInfo()));
    for (const auto& format : formats) {
        for (const VkExtent2D& extent : extents) {
            for (uint32_t sharing = 0; sharing < 2; sharing++) {
                vk::video::dec::SurfaceCreateInfo createInfo;
                createInfo.format = format.format;
                createInfo.extent = extent;
                createInfo.consumerUsage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                createInfo.pQueueFamilyIndices = (sharing != 0) ? shared.data() : nullptr;
                createInfo.queueFamilyIndexCount = (sharing != 0) ? static_cast<uint32_t>(shared.size()) : 0;
                vk::video::dec::SurfaceId id = vk::video::dec::NoSurface;
                const VkResult result = m_decodeDevice->CreateSurfaces(createInfo, 1, &id);
                const std::shared_ptr<vk::video::dec::DecodeSurface> surface =
                    (result == VK_SUCCESS) ? m_decodeDevice->FindSurface(id) : nullptr;
                VkMemoryRequirements requirements = {};
                if (surface) {
                    m_vkDevCtx->GetImageMemoryRequirements(*m_vkDevCtx, surface->image->GetImage(), &requirements);
                }
                printf("SurfaceMemory: %s %ux%u %s: result %d size %llu alignment %llu memoryTypeBits 0x%x sharingMode %d\n",
                       format.name, extent.width, extent.height,
                       (sharing != 0) ? ("concurrent families " + familyList).c_str() : "exclusive decode family", (int)result,
                       (unsigned long long)requirements.size, (unsigned long long)requirements.alignment, requirements.memoryTypeBits,
                       surface ? (int)surface->image->GetImageCreateInfo().sharingMode : -1);
                if (result == VK_SUCCESS) {
                    m_decodeDevice->DestroySurface(id);
                }
            }
        }
    }
    fflush(stdout);
}

VkResult VulkanVideoProcessor::ContextDestroyCheck()
{
    std::vector<vk::video::dec::SurfaceId> surfaces;
    for (const vk::video::dec::SurfaceId id : m_explicitSurfaces) {
        if (id != vk::video::dec::NoSurface) {
            surfaces.push_back(id);
        }
    }
    // The context goes with its last reference: its jobs, its query pool and its own hold on its
    // timeline. The surfaces stay with the device.
    const std::weak_ptr<vk::video::dec::IDecodeContext> context = m_decodeContext;
    m_decodeContext = nullptr;
    m_vkVideoDecoder = nullptr;
    const bool destroyed = context.expired();

    uint32_t waitSuccess = 0, waitOther = 0, querySuccess = 0, queryBusy = 0, queryOther = 0, decodeErrors = 0;
    std::thread waiter([&]() {
        for (const vk::video::dec::SurfaceId id : surfaces) {
            const VkResult waited = m_decodeDevice->WaitSurface(id, 5ULL * 1000 * 1000 * 1000);
            (waited == VK_SUCCESS) ? waitSuccess++ : waitOther++;
            vk::video::dec::SurfaceStatus status;
            const VkResult queried = m_decodeDevice->QuerySurface(id, &status);
            if (queried != VK_SUCCESS) {
                queryOther++;
                continue;
            }
            querySuccess++;
            if (status.busy) {
                queryBusy++;
            }
            if (status.decodeResult != VK_SUCCESS) {
                decodeErrors++;
            }
        }
    });
    waiter.join();
    printf("ContextDestroyCheck: context destroyed %d; %zu surfaces; WaitSurface VK_SUCCESS %u, other %u; QuerySurface "
           "VK_SUCCESS %u (busy %u, decode errors %u), other %u\n",
           destroyed ? 1 : 0, surfaces.size(), waitSuccess, waitOther, querySuccess, queryBusy, decodeErrors, queryOther);
    fflush(stdout);
    return (destroyed && (waitOther == 0) && (queryOther == 0) && (queryBusy == 0)) ? VK_SUCCESS : VK_ERROR_UNKNOWN;
}

VkResult VulkanVideoProcessor::ContextStressTest(uint32_t iterations)
{
    // One thread submits transfer work on the decode queue the contexts use, through the queue's
    // mutex, as a VA-API client's copy does, while this one creates, reconfigures and destroys
    // contexts. A context waits for its own decodes only, so the submits never wait on it and it
    // never touches the queue outside the mutex.
    const bool transfer = (m_vkDevCtx->GetVideoDecodeQueueFlag() & VK_QUEUE_TRANSFER_BIT) != 0;
    VkSharedBaseObj<VkBufferResource> buffer;
    VkResult result = VkBufferResource::Create(m_vkDevCtx, VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT,
                                               4 * 1024 * 1024, buffer);
    if (result != VK_SUCCESS) {
        return result;
    }
    VkCommandPool commandPool = VK_NULL_HANDLE;
    VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    VkCommandPoolCreateInfo poolInfo = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = m_vkDevCtx->GetVideoDecodeQueueFamilyIdx();
    result = m_vkDevCtx->CreateCommandPool(*m_vkDevCtx, &poolInfo, nullptr, &commandPool);
    VkCommandBufferAllocateInfo allocateInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    allocateInfo.commandPool = commandPool;
    allocateInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    allocateInfo.commandBufferCount = 1;
    if (result == VK_SUCCESS) {
        result = m_vkDevCtx->AllocateCommandBuffers(*m_vkDevCtx, &allocateInfo, &commandBuffer);
    }
    const VkFenceCreateInfo fenceInfo = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (result == VK_SUCCESS) {
        result = m_vkDevCtx->CreateFence(*m_vkDevCtx, &fenceInfo, nullptr, &fence);
    }

    std::atomic<bool> done(false);
    uint64_t submits = 0, submitErrors = 0, timeouts = 0;
    std::thread submitter([&]() {
        while ((result == VK_SUCCESS) && !done.load()) {
            const VkCommandBufferBeginInfo beginInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                                        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            m_vkDevCtx->BeginCommandBuffer(commandBuffer, &beginInfo);
            if (transfer) {
                m_vkDevCtx->CmdFillBuffer(commandBuffer, buffer->GetBuffer(), 0, VK_WHOLE_SIZE, static_cast<uint32_t>(submits));
            }
            m_vkDevCtx->EndCommandBuffer(commandBuffer);
            VkCommandBufferSubmitInfoKHR commandBufferInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO_KHR, nullptr, commandBuffer, 0};
            VkSubmitInfo2KHR submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2_KHR};
            submitInfo.commandBufferInfoCount = 1;
            submitInfo.pCommandBufferInfos = &commandBufferInfo;
            if (m_vkDevCtx->MultiThreadedQueueSubmit(VulkanDeviceContext::DECODE, m_contextQueueIndx, 1, &submitInfo, fence,
                                                     "Stress transfer") != VK_SUCCESS) {
                submitErrors++;
                break;
            }
            submits++;
            if (m_vkDevCtx->WaitForFences(*m_vkDevCtx, 1, &fence, VK_TRUE, 10ULL * 1000 * 1000 * 1000) != VK_SUCCESS) {
                timeouts++;
                break;
            }
            m_vkDevCtx->ResetFences(*m_vkDevCtx, 1, &fence);
        }
    });

    // An H.264 High 4:2:0 8-bit stream that changes size: the update reconfigures a live context.
    vk::video::dec::DecodeFormat format;
    format.codec = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
    format.codecProfile = STD_VIDEO_H264_PROFILE_IDC_HIGH;
    format.codedExtent = {1920, 1088};
    format.displayArea = {{0, 0}, {1920, 1080}};
    format.minPictureCount = 8;
    format.dpbSlotCount = 17;
    uint32_t configured = 0, failures = 0;
    for (uint32_t i = 0; (i < iterations) && (result == VK_SUCCESS); i++) {
        vk::video::dec::DecodeContextCreateInfo info;
        info.queueIndex = m_contextQueueIndx;
        info.implicitSurfaces = !m_contextExplicit;
        VkSharedBaseObj<vk::video::dec::IDecodeContext> context;
        if (m_decodeDevice->CreateContext(info, context) != VK_SUCCESS) {
            failures++;
            continue;
        }
        vk::video::dec::ConfigureResult configureResult;
        format.sequenceUpdate = false;
        format.codedExtent = {1920, 1088};
        VkResult configuredResult = context->Configure(format, &configureResult);
        if (configuredResult == VK_SUCCESS) {
            format.sequenceUpdate = true;
            format.codedExtent = {1280, 720};
            configuredResult = context->Configure(format, &configureResult);
        }
        (configuredResult == VK_SUCCESS) ? configured++ : failures++;
        context = nullptr;
    }
    done = true;
    submitter.join();
    m_vkDevCtx->DestroyFence(*m_vkDevCtx, fence, nullptr);
    m_vkDevCtx->DestroyCommandPool(*m_vkDevCtx, commandPool, nullptr);
    printf("ContextStressTest: %u iterations, %u configured twice, %u failed; %llu transfer submits%s, %llu submit errors, "
           "%llu fence timeouts\n",
           iterations, configured, failures, (unsigned long long)submits, transfer ? "" : " (empty: no transfer on the queue)",
           (unsigned long long)submitErrors, (unsigned long long)timeouts);
    fflush(stdout);
    if (result != VK_SUCCESS) {
        return result;
    }
    return ((failures == 0) && (submitErrors == 0) && (timeouts == 0)) ? VK_SUCCESS : VK_ERROR_UNKNOWN;
}

VkResult VulkanVideoProcessor::ExplicitSurface(uint32_t picture, vk::video::dec::SurfaceId* pId)
{
    if (picture >= m_explicitSurfaces.size()) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    vk::video::dec::SurfaceCreateInfo createInfo;
    m_vkVideoDecoder->GetSurfaceRequirements(&createInfo.format, &createInfo.extent);
    const vk::video::dec::SurfaceId mapped = m_explicitSurfaces[picture];
    if (mapped != vk::video::dec::NoSurface) {
        const std::shared_ptr<vk::video::dec::DecodeSurface> surface = m_decodeDevice->FindSurface(mapped);
        if (surface && (surface->format == createInfo.format) && (surface->extent.width >= createInfo.extent.width) &&
            (surface->extent.height >= createInfo.extent.height)) {
            *pId = mapped;
            return VK_SUCCESS;
        }
        // The picture is decoded again at a larger size or another format: the device frees the old
        // image once no job or slot holds it.
        m_decodeDevice->DestroySurface(mapped);
        m_explicitSurfaces[picture] = vk::video::dec::NoSurface;
    }
    // Profile-independent, as a VA-API client's surfaces made before the profile is known are.
    createInfo.consumerUsage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const std::vector<uint32_t> families = m_settings.surfaceSharing ? SharingQueueFamilies() : std::vector<uint32_t>();
    createInfo.pQueueFamilyIndices = families.data();
    createInfo.queueFamilyIndexCount = static_cast<uint32_t>(families.size());
    vk::video::dec::SurfaceId id = vk::video::dec::NoSurface;
    const VkResult result = m_decodeDevice->CreateSurfaces(createInfo, 1, &id);
    if (result != VK_SUCCESS) {
        LOG_ERROR("A surface of %u x %u could not be created (%d)\n", createInfo.extent.width, createInfo.extent.height, (int)result);
        return result;
    }
    m_explicitSurfaces[picture] = id;
    *pId = id;
    return VK_SUCCESS;
}

uint32_t VulkanVideoProcessor::ExplicitPicture(vk::video::dec::SurfaceId id) const
{
    for (uint32_t picture = 0; picture < m_explicitSurfaces.size(); picture++) {
        if ((id != vk::video::dec::NoSurface) && (m_explicitSurfaces[picture] == id)) {
            return picture;
        }
    }
    return vk::video::dec::NoSurface;
}

VkResult VulkanVideoProcessor::ExplicitPacket(const vk::video::dec::DecodePacket& packet, vk::video::dec::DecodePacket& explicitPacket)
{
    explicitPacket = packet;
    // The second field of a pair is the picture its first field started: it keeps its surface.
    VkResult result = ExplicitSurface(packet.picture.target, &explicitPacket.picture.target);
    if ((result == VK_SUCCESS) && (packet.picture.output != vk::video::dec::NoSurface)) {
        result = ExplicitSurface(packet.picture.output, &explicitPacket.picture.output);
    }
    for (uint32_t i = 0; (result == VK_SUCCESS) && (i < packet.referenceCount); i++) {
        const uint32_t picture = packet.references[i].surface;
        if (picture != vk::video::dec::NoSurface) {
            explicitPacket.references[i].surface =
                (picture < m_explicitSurfaces.size()) ? m_explicitSurfaces[picture] : vk::video::dec::NoSurface;
        }
    }
    return result;
}

VkResult VulkanVideoProcessor::ConfigureContext(const vk::video::dec::DecodeFormat& format, vk::video::dec::ConfigureResult* pResult)
{
    VkResult result = VK_SUCCESS;
    if (m_settings.contextConfigureAsVa < 0) {
        m_contextFormat = format;
        result = m_decodeContext->Configure(format, pResult);
    } else {
        // A VA-API client knows the DPB slots it asks for, or none, and no largest size of the sequence.
        m_vaFormat = format;
        m_vaFormat.dpbSlotCount = static_cast<uint32_t>(m_settings.contextConfigureAsVa);
        m_vaFormat.maxCodedExtent = {};
        m_contextFormat = m_vaFormat;
        result = m_decodeContext->Configure(m_vaFormat, pResult);
    }
    if (result == VK_SUCCESS) {
        m_contextConfigured = *pResult;
    }
    return result;
}

VkResult VulkanVideoProcessor::SubmitContextPicture(const vk::video::dec::DecodePacket& packet, vk::video::dec::SubmitResult* pResult)
{
    VkResult result = VK_SUCCESS;
    // --contextForceRecreateAt: a sequence update larger than the session recreates it.
    if ((m_settings.contextForceRecreateAt >= 0) && (m_contextSubmitted == static_cast<uint64_t>(m_settings.contextForceRecreateAt))) {
        vk::video::dec::DecodeFormat larger = m_contextFormat;
        larger.codedExtent.width = m_contextConfigured.sessionMaxCodedExtent.width + 64;
        larger.displayArea = {{0, 0}, larger.codedExtent};
        larger.sequenceUpdate = true;
        vk::video::dec::ConfigureResult configureResult;
        result = m_decodeContext->Configure(larger, &configureResult);
        printf("ContextForceRecreate: before picture %llu, %u x %u: result %d, session recreated %d\n",
               (unsigned long long)m_contextSubmitted, larger.codedExtent.width, larger.codedExtent.height, (int)result,
               configureResult.sessionRecreated ? 1 : 0);
        if (result != VK_SUCCESS) {
            return result;
        }
        m_contextConfigured = configureResult;
    }
    m_contextSubmitted++;
    // A VA-API client configures a VP9 or AV1 context again for each frame size: a sequence update
    // with the picture's size, before the picture.
    const bool frameSized = (m_vaFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) ||
                            (m_vaFormat.codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR);
    if ((m_settings.contextConfigureAsVa >= 0) && frameSized && (packet.setup.codedExtent.width != 0) &&
        ((packet.setup.codedExtent.width != m_vaFormat.codedExtent.width) ||
         (packet.setup.codedExtent.height != m_vaFormat.codedExtent.height))) {
        m_vaFormat.codedExtent = packet.setup.codedExtent;
        m_vaFormat.displayArea = {{0, 0}, packet.setup.codedExtent};
        m_vaFormat.sequenceUpdate = true;
        vk::video::dec::ConfigureResult configureResult;
        result = m_decodeContext->Configure(m_vaFormat, &configureResult);
        if (result != VK_SUCCESS) {
            LOG_ERROR("The context could not be configured for a frame of %u x %u (%d)\n", packet.setup.codedExtent.width,
                      packet.setup.codedExtent.height, (int)result);
            return result;
        }
        if (configureResult.sessionRecreated) {
            printf("ContextConfigure: the session was recreated for a frame of %u x %u\n", packet.setup.codedExtent.width,
                   packet.setup.codedExtent.height);
        }
    }
    if (m_contextExplicit) {
        vk::video::dec::DecodePacket explicitPacket;
        result = ExplicitPacket(packet, explicitPacket);
        if (result == VK_SUCCESS) {
            result = m_decodeContext->SubmitPicture(explicitPacket, pResult);
        }
    } else {
        result = m_decodeContext->SubmitPicture(packet, pResult);
    }
    if ((result == VK_SUCCESS) && m_settings.decodeSurfaceStatus && m_decodeDevice) {
        ReportSurfaceStatus(*pResult);
    }
    if ((result == VK_SUCCESS) && m_surfaceReader) {
        ReadSurface((pResult->output != vk::video::dec::NoSurface) ? pResult->output : pResult->target);
    }
    if (result != VK_SUCCESS) {
        m_contextRefused++;
    }
    // The parser names pictures by index: the released slots go back to it as picture indices. The
    // target and output stay surfaces for the display path below.
    if (m_contextExplicit) {
        for (uint32_t i = 0; i < pResult->releasedSurfaceCount; i++) {
            pResult->releasedSurfaces[i] = ExplicitPicture(pResult->releasedSurfaces[i]);
        }
    }
    const uint32_t target = packet.picture.target;
    if ((result != VK_SUCCESS) || (target >= m_contextPictures.size())) {
        return result;
    }
    ContextDecoded decoded;
    decoded.decodeOrder = m_contextDecodeOrder++;
    decoded.displayWidth = packet.picture.displayWidth;
    decoded.displayHeight = packet.picture.displayHeight;
    if ((packet.picture.output != vk::video::dec::NoSurface) && (packet.picture.output < m_contextPictures.size())) {
        // The parser gives the output picture back once it has handed the packet over: the player
        // holds it until the picture is decoded again, since a picture can be shown more than once
        // (AV1 show_existing_frame) and each showing shows the output.
        decoded.shownPicture = packet.picture.output;
        decoded.shownSurface = pResult->output;
        m_contextPictures[packet.picture.output].AddRef();
    } else {
        decoded.shownPicture = target;
        decoded.shownSurface = pResult->target;
    }
    m_contextPictures[target].m_decodeOrder = decoded.decodeOrder;
    // A picture decoded again before it was shown drops the output its earlier decode held.
    const auto previous = m_contextDecoded.find(target);
    if ((previous != m_contextDecoded.end()) && (previous->second.shownPicture != target)) {
        ReleaseContextPicture(previous->second.shownPicture);
    }
    m_contextDecoded[target] = decoded;
    return VK_SUCCESS;
}

VkResult VulkanVideoProcessor::QueueContextOutput(uint32_t picture, VkVideotimestamp timestamp)
{
    const auto decoded = m_contextDecoded.find(picture);
    if ((decoded == m_contextDecoded.end()) || (picture >= m_contextPictures.size())) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    ContextDisplay display;
    display.picture = picture;
    display.decoded = decoded->second;
    display.displayOrder = m_contextDisplayOrder++;
    display.timestamp = timestamp;
    // The display holds the picture and the output it shows until the shown frame is released.
    m_contextPictures[picture].AddRef();
    if (display.decoded.shownPicture != picture) {
        m_contextPictures[display.decoded.shownPicture].AddRef();
    }
    m_contextDisplayQueue.push_back(display);
    return VK_SUCCESS;
}

int32_t VulkanVideoProcessor::DequeueContextFrame(VulkanDecodedFrame* pFrame)
{
    if (m_contextDisplayQueue.empty()) {
        return 0;
    }
    const ContextDisplay display = m_contextDisplayQueue.front();
    m_contextDisplayQueue.pop_front();

    pFrame->Reset();
    pFrame->pictureIndex = static_cast<int32_t>(display.picture);
    pFrame->displayWidth = display.decoded.displayWidth;
    pFrame->displayHeight = display.decoded.displayHeight;
    pFrame->decodeOrder = display.decoded.decodeOrder;
    pFrame->displayOrder = display.displayOrder;
    pFrame->timestamp = static_cast<uint64_t>(display.timestamp);
    const std::shared_ptr<vk::video::dec::DecodeSurface> surface = m_decodeDevice->FindSurface(display.decoded.shownSurface);
    if (surface) {
        // The frame is complete when the surface's last write is.
        VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
        vk::video::dec::SurfaceWriter writer;
        surface->Waits(vk::video::dec::SurfaceAccessKind::Read, &layout, &writer);
        pFrame->frameCompleteSemaphore = writer.Semaphore();
        pFrame->frameCompleteDoneSemValue = writer.value;
        pFrame->outputImageLayout = layout;
    }
    if (m_frameToFile && (ReadBackContextFrame(display, pFrame) != VK_SUCCESS)) {
        LOG_ERROR("Picture %u could not be read back\n", display.picture);
    }

    // A picture shown twice before its first showing was released keeps one hold.
    const auto shown = m_contextShown.find(display.picture);
    if (shown != m_contextShown.end()) {
        ReleaseContextPicture(shown->second.picture);
        if (shown->second.decoded.shownPicture != shown->second.picture) {
            ReleaseContextPicture(shown->second.decoded.shownPicture);
        }
    }
    m_contextShown[display.picture] = display;
    return static_cast<int32_t>(m_contextDisplayQueue.size()) + 1;
}

int32_t VulkanVideoProcessor::ReleaseContextFrame(VulkanDecodedFrame* pFrame)
{
    if (pFrame->pictureIndex == -1) {
        return -1;
    }
    const uint32_t picture = static_cast<uint32_t>(pFrame->pictureIndex);
    pFrame->pictureIndex = -1;
    const auto shown = m_contextShown.find(picture);
    if (shown == m_contextShown.end()) {
        return -1;
    }
    const ContextDisplay display = shown->second;
    m_contextShown.erase(shown);
    if (display.decoded.shownPicture != display.picture) {
        ReleaseContextPicture(display.decoded.shownPicture);
        m_decodeContext->ReleaseSurface(display.decoded.shownPicture);
    }
    ReleaseContextPicture(display.picture);
    m_decodeContext->ReleaseSurface(display.picture);
    return 0;
}

VkResult VulkanVideoProcessor::ReadBackContextFrame(const ContextDisplay& display, VulkanDecodedFrame* pFrame)
{
    const std::shared_ptr<vk::video::dec::DecodeSurface> surface = m_decodeDevice->FindSurface(display.decoded.shownSurface);
    const VkParserDetectedVideoFormat* videoFormat = m_vkVideoDecoder->GetVideoFormatInfo();
    const VkMpFormatInfo* mpInfo = surface ? YcbcrVkFormatInfo(surface->format) : nullptr;
    if (!surface || (videoFormat == nullptr) || (mpInfo == nullptr)) {
        return VK_ERROR_INITIALIZATION_FAILED;
    }

    // The area the frame output reads: the sequence's display area, or for AV1 and VP9 the picture's
    // own coded size, within the surface, which is the size of its picture.
    const bool ownExtent = (videoFormat->codec == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) ||
                           (videoFormat->codec == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR);
    const VkOffset2D offset = ownExtent ? VkOffset2D{0, 0} : VkOffset2D{videoFormat->display_area.left, videoFormat->display_area.top};
    VkExtent2D extent = ownExtent ? surface->codedExtent
                                  : VkExtent2D{static_cast<uint32_t>(videoFormat->display_area.right - videoFormat->display_area.left),
                                               static_cast<uint32_t>(videoFormat->display_area.bottom - videoFormat->display_area.top)};
    extent.width = std::min(extent.width, surface->extent.width - std::min<uint32_t>(surface->extent.width, offset.x));
    extent.height = std::min(extent.height, surface->extent.height - std::min<uint32_t>(surface->extent.height, offset.y));

    // One host-visible image: the frame output reads each frame before the next is read back.
    const VkSemaphoreWaitInfo previousDone = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &m_readbackTimeline, &m_readbackValue};
    VkResult result = m_vkDevCtx->WaitSemaphores(*m_vkDevCtx, &previousDone, 10ULL * 1000 * 1000 * 1000);
    if (result != VK_SUCCESS) {
        return result;
    }
    bool newImage = false;
    if (!m_readbackImage || (m_readbackImage->GetImageCreateInfo().format != surface->format) ||
        (m_readbackImage->GetImageCreateInfo().extent.width < extent.width) ||
        (m_readbackImage->GetImageCreateInfo().extent.height < extent.height)) {
        VkImageCreateInfo imageInfo = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = surface->format;
        imageInfo.extent = {vk::alignedSize(std::max(extent.width, m_readbackImage ? m_readbackImage->GetImageCreateInfo().extent.width : 0u), 2u),
                            vk::alignedSize(std::max(extent.height, m_readbackImage ? m_readbackImage->GetImageCreateInfo().extent.height : 0u), 2u),
                            1};
        imageInfo.mipLevels = 1;
        imageInfo.arrayLayers = 1;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_LINEAR;
        imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        m_readbackView = nullptr;
        m_readbackImage = nullptr;
        result = VkImageResource::Create(m_vkDevCtx, &imageInfo,
                                         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                             VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
                                         m_readbackImage);
        if (result != VK_SUCCESS) {
            return result;
        }
        VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        result = VkImageResourceView::Create(m_vkDevCtx, m_readbackImage, range, m_readbackView);
        if (result != VK_SUCCESS) {
            return result;
        }
        newImage = true;
    }

    VkImageCopy regions[2] = {};
    const uint32_t planeCount = (mpInfo->vkPlaneFormat[1] != VK_FORMAT_UNDEFINED) ? 2 : 1;
    for (uint32_t plane = 0; plane < planeCount; plane++) {
        VkImageCopy& region = regions[plane];
        const VkImageAspectFlagBits aspect = (plane == 0) ? VK_IMAGE_ASPECT_PLANE_0_BIT : VK_IMAGE_ASPECT_PLANE_1_BIT;
        region.srcSubresource = {static_cast<VkImageAspectFlags>(aspect), 0, surface->arrayLayer, 1};
        region.dstSubresource = {static_cast<VkImageAspectFlags>(aspect), 0, 0, 1};
        region.srcOffset = {offset.x, offset.y, 0};
        region.extent = {extent.width, extent.height, 1};
        if (plane == 1) {
            if (mpInfo->planesLayout.secondaryPlaneSubsampledX != 0) {
                region.srcOffset.x = (region.srcOffset.x + 1) / 2;
                region.extent.width = (region.extent.width + 1) / 2;
            }
            if (mpInfo->planesLayout.secondaryPlaneSubsampledY != 0) {
                region.srcOffset.y = (region.srcOffset.y + 1) / 2;
                region.extent.height = (region.extent.height + 1) / 2;
            }
        }
    }

    m_vkDevCtx->ResetCommandBuffer(m_readbackCommandBuffer, 0);
    const VkCommandBufferBeginInfo beginInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                                VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    m_vkDevCtx->BeginCommandBuffer(m_readbackCommandBuffer, &beginInfo);
    const VkImageSubresourceRange srcRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, surface->arrayLayer, 1};
    const VkImageSubresourceRange dstRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    // The surface keeps the layout the decode context tracks for it. The copy moves it to a transfer
    // layout and back, a write: it waits for the last write and every read since.
    VkImageLayout surfaceLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    const std::vector<vk::video::dec::SurfaceWait> waits = surface->Waits(vk::video::dec::SurfaceAccessKind::Write, &surfaceLayout);
    // On a copy family other than the decode's the semaphores order the copy after the decode and the
    // barriers name no decode stage.
    const bool onCopyFamily = m_vkDevCtx->HasSeparateVideoDecodeCopyQueueFamily();
    const VkPipelineStageFlags2KHR decodeStage = onCopyFamily ? VK_PIPELINE_STAGE_2_NONE_KHR : VK_PIPELINE_STAGE_2_VIDEO_DECODE_BIT_KHR;
    const VkAccessFlags2KHR decodeWriteAccess = onCopyFamily ? 0 : VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR;
    const VkAccessFlags2KHR decodeAccess =
        onCopyFamily ? 0 : (VK_ACCESS_2_VIDEO_DECODE_READ_BIT_KHR | VK_ACCESS_2_VIDEO_DECODE_WRITE_BIT_KHR);
    const VkImageMemoryBarrier2KHR beforeCopy[2] = {
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, nullptr, decodeStage, decodeWriteAccess, VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR,
         VK_ACCESS_2_TRANSFER_READ_BIT_KHR, surfaceLayout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_QUEUE_FAMILY_IGNORED,
         VK_QUEUE_FAMILY_IGNORED, surface->image->GetImage(), srcRange},
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, nullptr, VK_PIPELINE_STAGE_2_HOST_BIT_KHR, VK_ACCESS_2_HOST_READ_BIT_KHR,
         VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
         newImage ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED,
         VK_QUEUE_FAMILY_IGNORED, m_readbackImage->GetImage(), dstRange},
    };
    VkDependencyInfoKHR dependencyInfo = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
    dependencyInfo.imageMemoryBarrierCount = 2;
    dependencyInfo.pImageMemoryBarriers = beforeCopy;
    m_vkDevCtx->CmdPipelineBarrier2KHR(m_readbackCommandBuffer, &dependencyInfo);
    m_vkDevCtx->CmdCopyImage(m_readbackCommandBuffer, surface->image->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                             m_readbackImage->GetImage(), VK_IMAGE_LAYOUT_GENERAL, planeCount, regions);
    const VkImageMemoryBarrier2KHR afterCopy[2] = {
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, nullptr, VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, 0, decodeStage, decodeAccess,
         VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, surfaceLayout, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
         surface->image->GetImage(), srcRange},
        {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR, nullptr, VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR, VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR,
         VK_PIPELINE_STAGE_2_HOST_BIT_KHR, VK_ACCESS_2_HOST_READ_BIT_KHR, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
         VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, m_readbackImage->GetImage(), dstRange},
    };
    dependencyInfo.pImageMemoryBarriers = afterCopy;
    m_vkDevCtx->CmdPipelineBarrier2KHR(m_readbackCommandBuffer, &dependencyInfo);
    m_vkDevCtx->EndCommandBuffer(m_readbackCommandBuffer);

    // The copy waits for the surface's accesses, and signals the next readback value.
    std::vector<VkSemaphoreSubmitInfoKHR> waitInfos;
    for (const vk::video::dec::SurfaceWait& wait : waits) {
        VkSemaphoreSubmitInfoKHR waitInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
        waitInfo.semaphore = wait.timeline->Semaphore();
        waitInfo.value = wait.value;
        waitInfo.stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR;
        waitInfos.push_back(waitInfo);
    }
    VkSemaphoreSubmitInfoKHR signalInfo = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO_KHR};
    signalInfo.semaphore = m_readbackTimeline;
    signalInfo.value = m_readbackValue + 1;
    signalInfo.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkCommandBufferSubmitInfoKHR commandBufferInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO_KHR};
    commandBufferInfo.commandBuffer = m_readbackCommandBuffer;
    VkSubmitInfo2KHR submitInfo = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2_KHR};
    submitInfo.waitSemaphoreInfoCount = static_cast<uint32_t>(waitInfos.size());
    submitInfo.pWaitSemaphoreInfos = waitInfos.data();
    submitInfo.commandBufferInfoCount = 1;
    submitInfo.pCommandBufferInfos = &commandBufferInfo;
    submitInfo.signalSemaphoreInfoCount = 1;
    submitInfo.pSignalSemaphoreInfos = &signalInfo;
    result = onCopyFamily ? m_vkDevCtx->MultiThreadedQueueSubmit(VulkanDeviceContext::DECODE_COPY, 0, 1, &submitInfo, VK_NULL_HANDLE,
                                                                 "Surface readback", display.displayOrder)
                          : m_vkDevCtx->MultiThreadedQueueSubmit(VulkanDeviceContext::DECODE, m_contextQueueIndx, 1, &submitInfo,
                                                                 VK_NULL_HANDLE, "Surface readback", display.displayOrder);
    if (result != VK_SUCCESS) {
        return result;
    }
    m_readbackValue++;
    m_decodeDevice->SetSurfaceAccess(display.decoded.shownSurface, vk::video::dec::SurfaceAccessKind::Write, surfaceLayout,
                                     m_readbackTimelineHolder, m_readbackValue);

    pFrame->imageViews[VulkanDecodedFrame::IMAGE_VIEW_TYPE_LINEAR].view = m_readbackView;
    pFrame->imageViews[VulkanDecodedFrame::IMAGE_VIEW_TYPE_LINEAR].inUse = true;
    pFrame->frameCompleteSemaphore = m_readbackTimeline;
    pFrame->frameCompleteDoneSemValue = m_readbackValue;
    return VK_SUCCESS;
}
