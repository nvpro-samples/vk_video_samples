/*
 * Copyright 2024 NVIDIA Corporation.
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

#include <iostream>

#include "VkCodecUtils/DecoderConfig.h"
#include "vulkan_video_decoder.h"
#include "VkVSCommon.h"
#include "VkVideoCore/VkVideoCoreProfile.h"
#include "VkCodecUtils/VulkanFrame.h"
#include "VkCodecUtils/VulkanDecoderFrameProcessor.h"
#include "VkDecoderUtils/VideoStreamDemuxer.h"
#include "VkPresent/GlfwPresenter.h"

static void DumpDecoderStreamInfo(VkSharedBaseObj<VulkanVideoDecoder>& vulkanVideoDecoder)
{
    const VkVideoProfileInfoKHR videoProfileInfo = vulkanVideoDecoder->GetVkProfile();

    const VkExtent3D extent = vulkanVideoDecoder->GetVideoExtent();

    std::cout << "Test Video Input Information" << std::endl
               << "\tCodec        : " << VkVideoCoreProfile::CodecToName(videoProfileInfo.videoCodecOperation) << std::endl
               << "\tCoded size   : [" << extent.width << ", " << extent.height << "]" << std::endl
               << "\tChroma Subsampling:";

    VkVideoCoreProfile::DumpFormatProfiles(&videoProfileInfo);
    std::cout << std::endl;
}

static int StreamExitCode(const VkSharedBaseObj<VulkanVideoDecoder>& vulkanVideoDecoder)
{
    return ExitCodeFromDecodedStream(vulkanVideoDecoder->GetStreamResult(),
                                     vulkanVideoDecoder->GetVideoFrameCount(),
                                     vulkanVideoDecoder->GetVideoSequenceResult(),
                                     vulkanVideoDecoder->GetUnsupportedPictureCount());
}

int main(int argc, const char** argv)
{
    std::cout << "Enter decoder test" << std::endl;

    DecoderConfig decoderConfig(argv[0]);
    bool configResult = decoderConfig.ParseArgs(argc, argv);
    if (!configResult && (decoderConfig.help == true)) {
        return 0;
    } else if (!configResult) {
        return EXIT_FAILURE;
    }

    VkSharedBaseObj<VideoStreamDemuxer> videoStreamDemuxer;
    VkResult result = VideoStreamDemuxer::Create(decoderConfig.videoFileName.c_str(),
                                                decoderConfig.forceParserType,
                                                decoderConfig.enableStreamDemuxing,
                                                decoderConfig.initialWidth,
                                                decoderConfig.initialHeight,
                                                decoderConfig.initialBitdepth,
                                                decoderConfig.initialChroma,
                                                videoStreamDemuxer);
    if (result != VK_SUCCESS) {
        assert(!"Can't initialize the VideoStreamDemuxer!");
        return result;
    }

    const VkVideoCodecOperationFlagsKHR videoCodecOperation =
            (decoderConfig.forceParserType != VK_VIDEO_CODEC_OPERATION_NONE_KHR) ?
                 decoderConfig.forceParserType :
               ((videoStreamDemuxer != nullptr) ? videoStreamDemuxer->GetVideoCodec() : VK_VIDEO_CODEC_OPERATION_NONE_KHR);


    VulkanDeviceContext vkDevCtxt;
    if (!decoderConfig.noPresent) {
        // The surface extensions of the window system the presenter opens its window on.
        std::vector<const char*> windowExtensions;
        if (GlfwPresenter::GetRequiredInstanceExtensions(windowExtensions) != VK_SUCCESS) {
            LOG_ERROR("Cannot present: no window system. Use --noPresent to decode without one.\n");
            return EXIT_FAILURE;
        }
        for (const char* extension : windowExtensions) {
            vkDevCtxt.AddReqInstanceExtension(extension);
        }
    }
    result = vkDevCtxt.InitVulkanDecoderDevice(decoderConfig.appName.c_str(),
                                               VK_NULL_HANDLE,
                                               videoCodecOperation,
                                               !decoderConfig.noPresent,
                                               false,  // no direct-to-display
                                               decoderConfig.validate,
                                               decoderConfig.validateVerbose,
                                               decoderConfig.verbose,
                                               decoderConfig.inlineSessionParameters != 0);

    if (result != VK_SUCCESS) {
        fprintf(stderr, "Could not initialize the Vulkan decoder device!\n");
        return IsVideoUnsupportedResult(result) ? VVS_EXIT_UNSUPPORTED : EXIT_FAILURE;
    }


    const int32_t numDecodeQueues = ((decoderConfig.queueId != 0) ||
                                     (decoderConfig.enableHwLoadBalancing != 0)) ?
                                     -1 : // all available HW decoders
                                      1;  // only one HW decoder instance

    VkQueueFlags requestVideoDecodeQueueMask = VK_QUEUE_VIDEO_DECODE_BIT_KHR;

    if (decoderConfig.selectVideoWithComputeQueue) {
        requestVideoDecodeQueueMask |= VK_QUEUE_COMPUTE_BIT;
    }

    VkQueueFlags requestVideoComputeQueueMask = 0;
    if (decoderConfig.enablePostProcessFilter != -1) {
        requestVideoComputeQueueMask = VK_QUEUE_COMPUTE_BIT;
    }

    VkVideoCodecOperationFlagsKHR videoCodec = decoderConfig.forceParserType != VK_VIDEO_CODEC_OPERATION_NONE_KHR ? 
                                                        decoderConfig.forceParserType :
                                                        videoStreamDemuxer->GetVideoCodec();

    if (decoderConfig.noPresent == false) {

        VkSharedBaseObj<Shell> displayShell;
        const Shell::Configuration configuration(decoderConfig.appName.c_str(),
                                                 decoderConfig.backBufferCount);

        result = GlfwPresenter::Create(&vkDevCtxt, configuration, displayShell);
        if (result != VK_SUCCESS) {
            fprintf(stderr, "Can't allocate display shell!\n");
            return EXIT_FAILURE;
        }

        result = vkDevCtxt.InitPhysicalDevice(decoderConfig.deviceId, decoderConfig.deviceUUID,
                                              (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_TRANSFER_BIT |
                                              requestVideoComputeQueueMask |
                                              requestVideoDecodeQueueMask),
                                              displayShell.get(),
                                              requestVideoDecodeQueueMask,
                                              videoCodec,
                                              0,
                                              VK_VIDEO_CODEC_OPERATION_NONE_KHR);
        if (result != VK_SUCCESS) {
            fprintf(stderr, "Can't initialize the Vulkan physical device!\n");
            return IsVideoUnsupportedResult(result) ? VVS_EXIT_UNSUPPORTED : EXIT_FAILURE;
        }
        assert(displayShell->CanPresent(vkDevCtxt.getPhysicalDevice(),
                                                  vkDevCtxt.GetPresentQueueFamilyIdx()));

        vkDevCtxt.CreateVulkanDevice(numDecodeQueues,
                                     0, // num encode queues
                                     videoCodec,
                                     false, //  createTransferQueue
                                     true,  // createGraphicsQueue
                                     true,  // createDisplayQueue
                                     requestVideoComputeQueueMask != 0  // createComputeQueue
                                     );


        VkSharedBaseObj<VkVideoFrameOutput> frameToFile;
        if (!decoderConfig.outputFileName.empty()) {
            const char* crcOutputFile = decoderConfig.outputcrcPerFrame ? decoderConfig.crcOutputFileName.c_str() : nullptr;
            result = VkVideoFrameOutput::Create(decoderConfig.outputFileName.c_str(),
                                              decoderConfig.outputy4m,
                                              decoderConfig.outputcrcPerFrame,
                                              crcOutputFile,
                                              decoderConfig.crcInitValue,
                                              frameToFile);
            if (result != VK_SUCCESS) {
                fprintf(stderr, "Error creating output file %s\n", decoderConfig.outputFileName.c_str());
                return EXIT_FAILURE;
            }
        }

        VkSharedBaseObj<VulkanVideoDecoder> vulkanVideoDecoder;
        result = CreateVulkanVideoDecoder(&vkDevCtxt,
                                        vkDevCtxt.getInstance(),
                                        vkDevCtxt.getPhysicalDevice(),
                                        vkDevCtxt.getDevice(),
                                        videoStreamDemuxer,
                                        frameToFile,
                                        displayShell.get(),
                                        argc, argv,
                                        vulkanVideoDecoder);
        if (result != VK_SUCCESS) {
            fprintf(stderr, "Error creating video decoder\n");
            return IsVideoUnsupportedResult(result) ? VVS_EXIT_UNSUPPORTED : EXIT_FAILURE;
        }

        DumpDecoderStreamInfo(vulkanVideoDecoder);

        VkSharedBaseObj<VkVideoQueue<VulkanDecodedFrame>> videoQueue(vulkanVideoDecoder);
        DecoderFrameProcessorState frameProcessor(&vkDevCtxt, videoQueue, 0);

        displayShell->AttachFrameProcessor(frameProcessor);
        displayShell->RunLoop();

        std::cout << "Exit decoder test" << std::endl;
        return StreamExitCode(vulkanVideoDecoder);

    } else {

        result = vkDevCtxt.InitPhysicalDevice(decoderConfig.deviceId, decoderConfig.deviceUUID,
                                              (VK_QUEUE_TRANSFER_BIT        |
                                               requestVideoDecodeQueueMask  |
                                               requestVideoComputeQueueMask),
                                              nullptr,
                                              requestVideoDecodeQueueMask);
        if (result != VK_SUCCESS) {
            fprintf(stderr, "Can't initialize the Vulkan physical device!\n");
            return IsVideoUnsupportedResult(result) ? VVS_EXIT_UNSUPPORTED : EXIT_FAILURE;
        }

        result = vkDevCtxt.CreateVulkanDevice(numDecodeQueues,
                                              0,     // num encode queues
                                              videoCodec,
                                              // If no graphics or compute queue is requested, only video queues
                                              // will be created. Not all implementations support transfer on video queues,
                                              // so request a separate transfer queue for such implementations.
                                              ((vkDevCtxt.GetVideoDecodeQueueFlag() & VK_QUEUE_TRANSFER_BIT) == 0), //  createTransferQueue
                                              false, // createGraphicsQueue
                                              false, // createDisplayQueue
                                              requestVideoComputeQueueMask != 0   // createComputeQueue
                                              );
        if (result != VK_SUCCESS) {
            fprintf(stderr, "Failed to create Vulkan device!\n");
            return IsVideoUnsupportedResult(result) ? VVS_EXIT_UNSUPPORTED : EXIT_FAILURE;
        }

        VkSharedBaseObj<VkVideoFrameOutput> frameToFile;
        if (!decoderConfig.outputFileName.empty()) {
            const char* crcOutputFile = decoderConfig.outputcrcPerFrame ? decoderConfig.crcOutputFileName.c_str() : nullptr;
            result = VkVideoFrameOutput::Create(decoderConfig.outputFileName.c_str(),
                                              decoderConfig.outputy4m,
                                              decoderConfig.outputcrcPerFrame,
                                              crcOutputFile,
                                              decoderConfig.crcInitValue,
                                              frameToFile);
            if (result != VK_SUCCESS) {
                fprintf(stderr, "Error creating output file %s\n", decoderConfig.outputFileName.c_str());
                return EXIT_FAILURE;
            }
        }

        VkSharedBaseObj<VulkanVideoDecoder> vulkanVideoDecoder;
        result = CreateVulkanVideoDecoder(&vkDevCtxt,
                                          vkDevCtxt.getInstance(),
                                          vkDevCtxt.getPhysicalDevice(),
                                          vkDevCtxt.getDevice(),
                                          videoStreamDemuxer,
                                          frameToFile,
                                          nullptr,
                                          argc, argv,
                                          vulkanVideoDecoder);
        if (result != VK_SUCCESS) {
            fprintf(stderr, "Error creating video decoder\n");
            return IsVideoUnsupportedResult(result) ? VVS_EXIT_UNSUPPORTED : EXIT_FAILURE;
        }

        DumpDecoderStreamInfo(vulkanVideoDecoder);

        VkSharedBaseObj<VkVideoQueue<VulkanDecodedFrame>> videoQueue(vulkanVideoDecoder);
        DecoderFrameProcessorState frameProcessor(&vkDevCtxt, videoQueue, decoderConfig.decoderQueueSize);

        bool continueLoop = true;
        do {
            continueLoop = frameProcessor->OnFrame(0);
        } while (continueLoop);

        std::cout << "Exit decoder test" << std::endl;
        return StreamExitCode(vulkanVideoDecoder);
    }
}


