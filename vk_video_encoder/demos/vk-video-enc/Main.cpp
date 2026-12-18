/*
 * Copyright 2022 NVIDIA Corporation.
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

#include <cstdlib>
#include <atomic>
#include <thread>
#include "VkVideoEncoder/VkEncoderConfig.h"
#include "VkVideoEncoder/VkVideoEncoder.h"
#include "VkCodecUtils/VulkanVideoDisplayQueue.h"
#include "VkCodecUtils/VulkanVideoEncodeDisplayQueue.h"
#include "VkCodecUtils/VulkanEncoderFrameProcessor.h"
#include "VkPresent/GlfwPresenter.h"
#include "VkVSCommon.h"
#include "Logger.h"

int main(int argc, const char* argv[])
{
    VkSharedBaseObj<EncoderConfig> encoderConfig;
    if (VK_SUCCESS != EncoderConfig::CreateCodecConfig(argc, argv, encoderConfig)) {
        return EXIT_FAILURE;
    }

    static const char* const requiredInstanceLayers[] = {
        "VK_LAYER_KHRONOS_validation",
        nullptr
    };

    static const char* const requiredInstanceExtensions[] = {
        VK_EXT_DEBUG_REPORT_EXTENSION_NAME,
        nullptr
    };

    static const char* const requiredWsiInstanceExtensions[] = {
        // Required generic WSI extensions
        VK_KHR_SURFACE_EXTENSION_NAME,
        nullptr
    };

    static const char* const requiredDeviceExtension[] = {
#if defined(__linux) || defined(__linux__) || defined(linux)
        VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_KHR_EXTERNAL_FENCE_FD_EXTENSION_NAME,
#endif
        VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME,
        VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
        VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME,
        VK_KHR_TIMELINE_SEMAPHORE_EXTENSION_NAME,
        nullptr
    };

    static const char* const requiredWsiDeviceExtension[] = {
        // Add the WSI required device extensions
        VK_KHR_SWAPCHAIN_EXTENSION_NAME,
#if !defined(VK_USE_PLATFORM_WIN32_KHR)
        // VK_EXT_DISPLAY_CONTROL_EXTENSION_NAME,
#endif
        nullptr
    };

    static const char* const optinalDeviceExtension[] = {
        VK_EXT_YCBCR_2PLANE_444_FORMATS_EXTENSION_NAME,
        VK_EXT_DESCRIPTOR_BUFFER_EXTENSION_NAME,
        VK_KHR_BUFFER_DEVICE_ADDRESS_EXTENSION_NAME,
        VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME,
        VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME,
        VK_NV_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_EXTENSION_NAME,
        nullptr
    };

    VulkanDeviceContext vkDevCtxt;

    if (encoderConfig->validate) {
        vkDevCtxt.AddReqInstanceLayers(requiredInstanceLayers);
        vkDevCtxt.AddReqInstanceExtensions(requiredInstanceExtensions);
    }

    // Add the Vulkan video required device extensions
    vkDevCtxt.AddReqDeviceExtensions(requiredDeviceExtension);
    vkDevCtxt.AddOptDeviceExtensions(optinalDeviceExtension);
    // A session with a quantization map (--qpMap, or the NVIDIA AQ map library) needs
    // VK_KHR_video_encode_quantization_map and its feature on the device.
    if (encoderConfig->enableQpMap) {
        static const char* const quantizationMapExtension[] = {
            VK_KHR_VIDEO_ENCODE_QUANTIZATION_MAP_EXTENSION_NAME,
            // Rate-limited delta maps (--qpMapRateLimited), where the device reports them.
            VK_NV_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_EXTENSION_NAME,
            nullptr
        };
        vkDevCtxt.AddOptDeviceExtensions(quantizationMapExtension);
    }
    // The NVIDIA AQ map library with downsampled pictures: the encode reads the pictures in
    // GENERAL (EncoderConfig::ResolveDownsampledPictures).
    if (encoderConfig->AdaptiveQuantizationMayReadDownsampledPictures()) {
        static const char* const unifiedImageLayoutsExtension[] = {
            VK_KHR_UNIFIED_IMAGE_LAYOUTS_EXTENSION_NAME,
            nullptr
        };
        vkDevCtxt.AddOptDeviceExtensions(unifiedImageLayoutsExtension);
    }
    // VVS_DEBUG_DRM_MODIFIER_LIST (VkImageResource) creates images with DRM format modifiers.
    if (getenv("VVS_DEBUG_DRM_MODIFIER_LIST") != nullptr) {
        static const char* const drmModifierDeviceExtension[] = {
            VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
            nullptr
        };
        vkDevCtxt.AddOptDeviceExtensions(drmModifierDeviceExtension);
    }

    /********** Start WSI instance extensions support *******************************************/
    if (encoderConfig->enableFramePresent) {
        std::vector<const char*> windowExtensions;
        if (GlfwPresenter::GetRequiredInstanceExtensions(windowExtensions) != VK_SUCCESS) {
            LOG_ERROR("Cannot present: no window system is available.\n");
            return EXIT_FAILURE;
        }
        for (const char* extension : windowExtensions) {
            vkDevCtxt.AddReqInstanceExtension(extension);
        }

        // Add the WSI required instance extensions
        vkDevCtxt.AddReqInstanceExtensions(requiredWsiInstanceExtensions);

        // Add the WSI required device extensions
        vkDevCtxt.AddReqDeviceExtensions(requiredWsiDeviceExtension);
    }
    /********** End WSI instance extensions support *******************************************/

    VkResult result = vkDevCtxt.InitVulkanDevice(encoderConfig->appName.c_str(), VK_NULL_HANDLE,
                                                 encoderConfig->verbose);
    if (result != VK_SUCCESS) {
        if (IsVideoUnsupportedResult(result)) {
            LOG_ERROR("Could not initialize Vulkan device: incompatible driver\n");
            return VVS_EXIT_UNSUPPORTED;
        }
        LOG_ERROR("Could not initialize the Vulkan device %d!\n", result);
        return EXIT_FAILURE;
    }

    result = vkDevCtxt.InitDebugReport(encoderConfig->validate,
                                       encoderConfig->validateVerbose);
    if (result != VK_SUCCESS) {
        return EXIT_FAILURE;
    }

    const bool supportsDisplay = true;
    const int32_t numEncodeQueues = ((encoderConfig->queueId != 0) ||
                                     (encoderConfig->enableHwLoadBalancing != 0)) ?
                                     -1 : // all available HW encoders
                                      1;  // only one HW encoder instance

    VkQueueFlags requestVideoEncodeQueueMask = VK_QUEUE_VIDEO_ENCODE_BIT_KHR;


    if (encoderConfig->selectVideoWithComputeQueue) {
        requestVideoEncodeQueueMask |= VK_QUEUE_COMPUTE_BIT;
    }

    VkQueueFlags requestVideoComputeQueueMask = 0;
    if (encoderConfig->IsPreprocessComputeFilterEnabled()) {
        requestVideoComputeQueueMask = VK_QUEUE_COMPUTE_BIT;
    }

    VkSharedBaseObj<VulkanVideoDisplayQueue<VulkanEncoderInputFrame>> videoDispayQueue;
    result = CreateVulkanVideoEncodeDisplayQueue(&vkDevCtxt,
                                                 encoderConfig->encodeWidth,
                                                 encoderConfig->encodeHeight,
                                                 encoderConfig->input.bpp,
                                                 encoderConfig->input.vkFormat,
                                                 videoDispayQueue);
    if (result != VK_SUCCESS) {
        return EXIT_FAILURE;
    }

    VkSharedBaseObj<FrameProcessor> frameProcessor;
    result = CreateEncoderFrameProcessor(&vkDevCtxt, frameProcessor);
    if (result != VK_SUCCESS) {
        return EXIT_FAILURE;
    }

    VkSharedBaseObj<VkVideoEncoder> encoder; // the encoder's instance
    // The window that shows the input frames: this application owns it and its queue.
    VkSharedBaseObj<Shell> displayShell;
    if (supportsDisplay && encoderConfig->enableFramePresent) {

        const Shell::Configuration configuration(encoderConfig->appName.c_str(),
                                                 4, // the display queue size
                                                 encoderConfig->encodeWidth,
                                                 encoderConfig->encodeHeight);
        result = GlfwPresenter::Create(&vkDevCtxt, configuration, displayShell);
        if (result != VK_SUCCESS) {
            LOG_ERROR("Can't allocate display shell! Out of memory!");
            return EXIT_FAILURE;
        }

        result = vkDevCtxt.InitPhysicalDevice(encoderConfig->deviceId, encoderConfig->deviceUUID,
                                              (VK_QUEUE_GRAPHICS_BIT |
                                              requestVideoComputeQueueMask |
                                              requestVideoEncodeQueueMask),
                                              displayShell.get(),
                                              0,
                                              VK_VIDEO_CODEC_OPERATION_NONE_KHR,
                                              requestVideoEncodeQueueMask,
                                              (VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR |
                                               VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR |
                                               VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR));
        if (result != VK_SUCCESS) {
            if (IsVideoUnsupportedResult(result)) {
                LOG_ERROR("Video encode queue family not supported by hardware/driver\n");
                return VVS_EXIT_UNSUPPORTED;
            }
            LOG_ERROR("Can't initialize the Vulkan physical device!\n");
            return EXIT_FAILURE;
        }
        assert(displayShell->CanPresent(vkDevCtxt.getPhysicalDevice(),
                                                   vkDevCtxt.GetPresentQueueFamilyIdx()));

        result = vkDevCtxt.CreateVulkanDevice(0, // num decode queues
                                              numEncodeQueues,   // num encode queues
                                              encoderConfig->codec,
                                              false,             // createTransferQueue
                                              true,              // createGraphicsQueue
                                              true,              // createDisplayQueue
                                              ((encoderConfig->selectVideoWithComputeQueue == 1) ||  // createComputeQueue
                                               encoderConfig->IsPreprocessComputeFilterEnabled())
                                              );
        if (result != VK_SUCCESS) {
            if (IsVideoUnsupportedResult(result)) {
                LOG_ERROR("Could not initialize the Vulkan device: unsupported feature!\n");
                return VVS_EXIT_UNSUPPORTED;
            }
            LOG_ERROR("Failed to create Vulkan device!\n");
            return EXIT_FAILURE;
        }

        result = VkVideoEncoder::CreateVideoEncoder(&vkDevCtxt, encoderConfig, encoder);
        if (result != VK_SUCCESS) {
            if (IsVideoUnsupportedResult(result)) {
                LOG_ERROR("Can't create the video encoder: unsupported feature!\n");
                return VVS_EXIT_UNSUPPORTED;
            }
            LOG_ERROR("Can't create the video encoder!\n");
            return EXIT_FAILURE;
        }

        if (displayShell && videoDispayQueue) {
            VkSharedBaseObj<VkVideoRefCountBase> videoQueue(videoDispayQueue);
            frameProcessor->AttachQueue(videoQueue);
            displayShell->AttachFrameProcessor(frameProcessor);
            result = encoder->AttachDisplayQueue(videoDispayQueue);
        }

        // std::this_thread::sleep_for(std::chrono::seconds(5));

    } else {

        // No display presentation and no decoder - just the encoder
        result = vkDevCtxt.InitPhysicalDevice(encoderConfig->deviceId, encoderConfig->deviceUUID,
                                              (requestVideoComputeQueueMask |
                                               requestVideoEncodeQueueMask  |
                                               VK_QUEUE_TRANSFER_BIT),
                                              nullptr,
                                              0,
                                              VK_VIDEO_CODEC_OPERATION_NONE_KHR,
                                              requestVideoEncodeQueueMask,
                                              encoderConfig->codec);
        if (result != VK_SUCCESS) {
            if (IsVideoUnsupportedResult(result)) {
                LOG_ERROR("Video encode queue family not supported by hardware/driver\n");
                return VVS_EXIT_UNSUPPORTED;
            }
            LOG_ERROR("Can't initialize the Vulkan physical device!\n");
            return EXIT_FAILURE;
        }

        result = vkDevCtxt.CreateVulkanDevice(0, // num decode queues
                                              numEncodeQueues,     // num encode queues
                                              encoderConfig->codec,
                                              // If no graphics or compute queue is requested, only video queues
                                              // will be created. Not all implementations support transfer on video queues,
                                              // so request a separate transfer queue for such implementations.
                                              ((vkDevCtxt.GetVideoEncodeQueueFlag() & VK_QUEUE_TRANSFER_BIT) == 0), //  createTransferQueue
                                              false, // createGraphicsQueue
                                              false, // createDisplayQueue
                                              ((encoderConfig->selectVideoWithComputeQueue == 1) ||  // createComputeQueue
                                               encoderConfig->IsPreprocessComputeFilterEnabled())
                                              );
        if (result != VK_SUCCESS) {
            if (IsVideoUnsupportedResult(result)) {
                LOG_ERROR("Failed to create Vulkan device: unsupported feature\n");
                return VVS_EXIT_UNSUPPORTED;
            }
            LOG_ERROR("Failed to create Vulkan device!\n");
            return EXIT_FAILURE;
        }

        result = VkVideoEncoder::CreateVideoEncoder(&vkDevCtxt, encoderConfig, encoder);
        if (result != VK_SUCCESS) {
            if (IsVideoUnsupportedResult(result)) {
                LOG_ERROR("Can't create the video encoder: unsupported feature\n");
                return VVS_EXIT_UNSUPPORTED;
            }
            LOG_ERROR("Can't create the video encoder!\n");
            return EXIT_FAILURE;
        }
    }

    // Encodes every input frame, then drains the encoder. With a window the frames are encoded on
    // another thread: GLFW's window and events stay on this one.
    uint32_t curFrameIndex = 0;
    bool completed = false;
    // Set when the window closes early and --stopEncodeOnDisplayClose asks to stop there.
    std::atomic<bool> stopEncoding(false);
    bool stoppedByDisplay = false;
    auto encodeFrames = [&]() {
        // Enter the encoding frame loop
        for(; curFrameIndex < encoderConfig->numFrames; curFrameIndex++) {

            if (stopEncoding) {
                stoppedByDisplay = true;
                break;
            }

            if (encoderConfig->enableFramePresent) {
                // Slow down the display rate to be able to examine the frames
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }

            if (encoderConfig->verboseFrameStruct) {
                LOG_S_INFO << "####################################################################################" << std::endl
                          << "Start processing current input frame index: " << curFrameIndex << std::endl;
            }

            VkSharedBaseObj<VkVideoEncoder::VkVideoEncodeFrameInfo> encodeFrameInfo;
            encoder->GetAvailablePoolNode(encodeFrameInfo);
            assert(encodeFrameInfo);
            // load frame data from the file
            result = encoder->LoadNextFrame(encodeFrameInfo);
            if (result != VK_SUCCESS) {
                LOG_S_ERROR << "processing input frame index: " << curFrameIndex << std::endl;
                break;
            }

            if (encoderConfig->verboseFrameStruct) {
                LOG_S_INFO << "End processing current input frame index: " << curFrameIndex << std::endl;
            }
        }

        // The drain carries the verdict from the encoder and assembly threads;
        // |result| carries the frame loop's own. Both are collected before
        // anything is reported, so the summary below describes the run that
        // actually happened.
        completed = encoder->WaitForThreadsToComplete();
    };

    if (displayShell) {
        std::atomic<bool> encodeDone(false);
        std::thread encodeThread([&]() {
            encodeFrames();
            encodeDone = true;
            // The window shows what is left, then the loop ends.
            videoDispayQueue->StopQueue();
            displayShell->QuitLoop();
        });
        displayShell->RunLoop();
        // The window is gone, at the end of the encode or before it. Frames still pending or added
        // later are dropped, and nothing waits on the window any more.
        videoDispayQueue->CloseQueue();
        const bool closedEarly = !encodeDone;
        if (closedEarly && encoderConfig->stopEncodeOnDisplayClose) {
            stopEncoding = true;
        }
        encodeThread.join();
        if (closedEarly) {
            LOG_S_INFO << "The display window closed before the encode ended." << std::endl;
        }
        if (videoDispayQueue->GetDroppedFrames() > 0) {
            LOG_S_INFO << videoDispayQueue->GetDroppedFrames() << " input frames were not shown." << std::endl;
        }
    } else {
        encodeFrames();
    }

    LOG_S_INFO << "Done processing " << curFrameIndex << " input frames!" << std::endl
              << "Encoded file's location is at " << encoderConfig->outputFileHandler.GetFileName()
              << std::endl;

    // THE EXIT STATUS IS THE ONLY THING A HARNESS READS. An encode that
    // stopped early leaves a bitstream behind either way -- a short one, or
    // an empty one when it stopped on the first frame -- so the file cannot
    // distinguish a finished run from an abandoned one and the status has to.
    if (result != VK_SUCCESS) {
        LOG_ERROR("Encoding stopped at input frame %u: the frame could "
                "not be read, staged, recorded or submitted (0x%x)\n",
                curFrameIndex, result);
        return EXIT_FAILURE;
    }
    if (stoppedByDisplay) {
        LOG_ERROR("Encoding stopped after %u input frames: the display window was closed "
                  "(--stopEncodeOnDisplayClose)\n", curFrameIndex);
        return completed ? VVS_EXIT_STOPPED : EXIT_FAILURE;
    }
    if (!completed) {
        LOG_ERROR("Encoding did not complete: the encoder reported a "
                "failure on one or more of the %u frames it was given\n",
                curFrameIndex);
        return EXIT_FAILURE;
    }
    return 0;
}
