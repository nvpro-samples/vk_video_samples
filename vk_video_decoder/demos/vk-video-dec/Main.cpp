/*
 * Copyright (C) 2016 Google, Inc.
 * Copyright 2020 NVIDIA Corporation.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <assert.h>
#include <string>
#include <vector>
#include <cstring>
#include <cstdio>

#include "VkCodecUtils/DecoderConfig.h"
#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkCodecUtils/VulkanVideoProcessor.h"
#include "VkCodecUtils/VulkanDecoderFrameProcessor.h"
#include "VkPresent/GlfwPresenter.h"
#include "VkCodecUtils/VkVideoFrameOutput.h"
#include "VkVSCommon.h"
#include "Logger.h"

static int StreamExitCode(const VulkanVideoProcessor& vulkanVideoProcessor)
{
    return ExitCodeFromDecodedStream(vulkanVideoProcessor.GetStreamResult(),
                                     vulkanVideoProcessor.GetVideoFrameCount(),
                                     vulkanVideoProcessor.GetVideoSequenceResult(),
                                     vulkanVideoProcessor.GetUnsupportedPictureCount());
}

int main(int argc, const char **argv)
{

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
        LOG_ERROR("Failed to initialize VideoStreamDemuxer for file: %s\n",
                decoderConfig.videoFileName.c_str());
        return EXIT_FAILURE;
    }

    const VkVideoCodecOperationFlagsKHR videoCodecOperation =
        (decoderConfig.forceParserType != VK_VIDEO_CODEC_OPERATION_NONE_KHR) ?
                decoderConfig.forceParserType :
                ((videoStreamDemuxer != nullptr) ? videoStreamDemuxer->GetVideoCodec() : VK_VIDEO_CODEC_OPERATION_NONE_KHR);

    VulkanDeviceContext vkDevCtxt;
#if defined(__linux__)
    if (decoderConfig.decodeSurfaces == 3) {
        // Imported surfaces: dma-bufs with a DRM format modifier.
        static const char* const dmaBufDeviceExtensions[] = {VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                                                             VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME, nullptr};
        vkDevCtxt.AddReqDeviceExtensions(dmaBufDeviceExtensions);
    }
#endif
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
        if (IsVideoUnsupportedResult(result)) {
            LOG_ERROR("Could not initialize the Vulkan decoder device with an incompatible driver!\n");
            return VVS_EXIT_UNSUPPORTED;
        }
        LOG_ERROR("Could not initialize the Vulkan decoder device %d!\n", result);
        return EXIT_FAILURE;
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
    if ((decoderConfig.enablePostProcessFilter != -1) || decoderConfig.surfaceAccessReader) {
        requestVideoComputeQueueMask = VK_QUEUE_COMPUTE_BIT;
    }
    // Writing the pictures to a file needs them linear. Where the decode family has no transfer the
    // compute filter writes them (VkVideoDecoderChooseLinearOutputPath): the compute family is looked
    // up for an output file, and its queue created when the decode family turns out to lack transfer.
    const bool linearOutputToFile = !decoderConfig.outputFileName.empty();
    const VkQueueFlags findComputeQueueMask = requestVideoComputeQueueMask | (linearOutputToFile ? VK_QUEUE_COMPUTE_BIT : 0);

    if (decoderConfig.noPresent == false) {

        VkSharedBaseObj<Shell> displayShell;
        const Shell::Configuration configuration(decoderConfig.appName.c_str(),
                                                 decoderConfig.backBufferCount);

        result = GlfwPresenter::Create(&vkDevCtxt, configuration, displayShell);
        if (result != VK_SUCCESS) {
            LOG_ERROR("Can't allocate display shell! Out of memory!");
            return EXIT_FAILURE;
        }

        result = vkDevCtxt.InitPhysicalDevice(decoderConfig.deviceId, decoderConfig.deviceUUID,
                                              (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_TRANSFER_BIT |
                                              findComputeQueueMask |
                                              requestVideoDecodeQueueMask),
                                              displayShell.get(),
                                              requestVideoDecodeQueueMask,
                                              videoCodecOperation,
                                              0,
                                              VK_VIDEO_CODEC_OPERATION_NONE_KHR);
        if (result != VK_SUCCESS) {
            if (IsVideoUnsupportedResult(result)) {
                LOG_ERROR("Video decode queue family not supported by hardware/driver\n");
                return VVS_EXIT_UNSUPPORTED;
            }
            LOG_ERROR("Can't initialize the Vulkan physical device! %d\n", result);
            return EXIT_FAILURE;
        }
        assert(displayShell->CanPresent(vkDevCtxt.getPhysicalDevice(),
                                                  vkDevCtxt.GetPresentQueueFamilyIdx()));

        vkDevCtxt.CreateVulkanDevice(numDecodeQueues,           // numDecodeQueues
                                     0,                         // num encode queues
                                     videoCodecOperation,       // videoCodecs
                                     false,                     // createTransferQueue
                                     true,                      // createGraphicsQueue
                                     true,                      // createDisplayQueue
                                     (requestVideoComputeQueueMask != 0) ||  // createComputeQueue
                                         (linearOutputToFile &&
                                          ((vkDevCtxt.GetVideoDecodeQueueFlag() & VK_QUEUE_TRANSFER_BIT) == 0))
                                     );

        VkSharedBaseObj<VulkanVideoProcessor> vulkanVideoProcessor;
        result = VulkanVideoProcessor::Create(decoderConfig, &vkDevCtxt, vulkanVideoProcessor);
        if (result != VK_SUCCESS) {
            return EXIT_FAILURE;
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
                LOG_ERROR("creating output file %s\n", decoderConfig.outputFileName.c_str());
                return EXIT_FAILURE;
            }
        }

        result = vulkanVideoProcessor->Initialize(&vkDevCtxt, videoStreamDemuxer, frameToFile, decoderConfig);
        if (result != VK_SUCCESS) {
            // Includes the profile the device simply cannot decode, which must
            // exit VVS_EXIT_UNSUPPORTED (69) rather than fall through to a
            // decode loop over an uninitialized decoder and then report success.
            LOG_ERROR("Could not initialize the video processor: %d\n", result);
            return ExitCodeFromVkResult(result);
        }

        VkSharedBaseObj<VkVideoQueue<VulkanDecodedFrame>> videoQueue(vulkanVideoProcessor);
        DecoderFrameProcessorState frameProcessor(&vkDevCtxt, videoQueue, 0);

        displayShell->AttachFrameProcessor(frameProcessor);

        displayShell->RunLoop();

        return StreamExitCode(*vulkanVideoProcessor);

    } else {

        result = vkDevCtxt.InitPhysicalDevice(decoderConfig.deviceId, decoderConfig.deviceUUID,
                                              (VK_QUEUE_TRANSFER_BIT        |
                                               requestVideoDecodeQueueMask  |
                                               findComputeQueueMask),
                                              nullptr,
                                              requestVideoDecodeQueueMask);
        if (result != VK_SUCCESS) {
            if (IsVideoUnsupportedResult(result)) {
                LOG_ERROR("Video decode queue family not supported by hardware/driver\n");
                return VVS_EXIT_UNSUPPORTED;
            }
            LOG_ERROR("Can't initialize the Vulkan physical device!\n");
            return EXIT_FAILURE;
        }


        result = vkDevCtxt.CreateVulkanDevice(numDecodeQueues,  // numDecodeQueues
                                              0,                // num encode queues
                                              videoCodecOperation,  // videoCodecs
                                              // If no graphics or compute queue is requested, only video queues
                                              // will be created. Not all implementations support transfer on video queues,
                                              // so request a separate transfer queue for such implementations.
                                              ((vkDevCtxt.GetVideoDecodeQueueFlag() & VK_QUEUE_TRANSFER_BIT) == 0), //  createTransferQueue
                                              false, // createGraphicsQueue
                                              false, // createDisplayQueue
                                              (requestVideoComputeQueueMask != 0) ||  // createComputeQueue
                                                  (linearOutputToFile &&
                                                   ((vkDevCtxt.GetVideoDecodeQueueFlag() & VK_QUEUE_TRANSFER_BIT) == 0))
                                              );
        if (result != VK_SUCCESS) {
            if (IsVideoUnsupportedResult(result)) {
                LOG_ERROR("Unable to create vulkan device with unsupported features\n");
                return VVS_EXIT_UNSUPPORTED;
            }
            LOG_ERROR("Failed to create Vulkan device!\n");
            return EXIT_FAILURE;
        }

        VkSharedBaseObj<VulkanVideoProcessor> vulkanVideoProcessor;
        result = VulkanVideoProcessor::Create(decoderConfig, &vkDevCtxt, vulkanVideoProcessor);
        if (result != VK_SUCCESS) {
            LOG_S_ERROR << "creating the decoder instance: " << result << std::endl;
            return EXIT_FAILURE;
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
                LOG_ERROR("creating output file %s\n", decoderConfig.outputFileName.c_str());
                return EXIT_FAILURE;
            }
        }

        result = vulkanVideoProcessor->Initialize(&vkDevCtxt, videoStreamDemuxer, frameToFile, decoderConfig);
        if (result != VK_SUCCESS) {
            // Includes the profile the device simply cannot decode, which must
            // exit VVS_EXIT_UNSUPPORTED (69) rather than fall through to a
            // decode loop over an uninitialized decoder and then report success.
            LOG_ERROR("Could not initialize the video processor: %d\n", result);
            return ExitCodeFromVkResult(result);
        }

        VkSharedBaseObj<VkVideoQueue<VulkanDecodedFrame>> videoQueue(vulkanVideoProcessor);
        DecoderFrameProcessorState frameProcessor(&vkDevCtxt, videoQueue, decoderConfig.decoderQueueSize);

        bool continueLoop = true;
        do {
            continueLoop = frameProcessor->OnFrame(0);
        } while (continueLoop);

        return StreamExitCode(*vulkanVideoProcessor);
    }
}
