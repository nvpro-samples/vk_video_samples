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

#ifndef _PROGRAMSETTINGS_H_
#define _PROGRAMSETTINGS_H_

#include <stdlib.h>
#include <string.h>
#include <iostream>
#include <fstream>
#include <string>
#include <vector>
#include <functional>
#include <algorithm>
#include <iomanip>
#include <sstream>
#include <cstdlib>
#include <cstring>
#include "vulkan_interfaces.h"
#include "VkCodecUtils/Helpers.h"
#include "Logger.h"

struct DecoderConfig {

     struct ArgSpec {
       const char *flag;
       const char *short_flag;
       int numArgs;
       const char *help;
       std::function<bool(const char **, const std::vector<ArgSpec> &)> lambda;
     };

    DecoderConfig(const char* programName) {
        appName = programName;
        initialWidth = 1920;
        initialHeight = 1080;
        initialBitdepth = 8;
        initialChroma = 420;
        videoWidth = 0;
        videoHeight = 0;
        queueCount = 1;
        numDecodeImagesInFlight = 8;
        numDecodeImagesToPreallocate = -1; // pre-allocate the maximum num of images
        numBitstreamBuffersToPreallocate = 8;
        backBufferCount = 3;
        ticksPerSecond = 30;
        vsync = true;

        verbose = false;
        validate = false;
        validateVerbose = false;

        noPresent = false;

        maxFrameCount = -1;
        videoFileName = "";
        loopCount = 1;
        queueId = 0;
        gpuIndex = -1;
        forceParserType = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
        decoderQueueSize = 5;
        dumpTestReleaseDelayUs = 0;
        dumpTestFailWaitDisplayOrder = -1;
        dumpTestFlushDelayUs = 0;
        dumpTestSkipDisplayOrder = -1;
        dumpTestStopReleaseDisplayOrder = -1;
        enablePostProcessFilter = -1,
        enableStreamDemuxing = true;
        deviceId = (uint32_t)-1;
        directMode = false;
        enableHwLoadBalancing = false;
        syncTestBitstreamCopy = false;
        syncTestGpuOnlyBitstream = false;
        preferDistinctOutput = false;
        decodeSurfaces = 0;
        contextDpb = false;
        decodeSurfaceStatus = false;
        contextDestroyCheck = false;
        contextStressIterations = 0;
        contextConfigureAsVa = -1;
        contextForceRecreateAt = -1;
        surfaceSharing = false;
        surfaceMemoryReport = false;
        surfaceAccessReader = false;
        importDmaBuf = false;
        selectVideoWithComputeQueue = false;
        noDeviceFallback = false;
        outputy4m = true; // by default, use Y4M
        outputcrcPerFrame = false;
        outputcrc = false;
        enableExternalConsumerExport = false;
        exportPreferCompressed = true;   // prefer L2-compressed DRM modifier by default
        exportPreferSmallestBlockHeight = true;
        inlineSessionParameters = false;
        crcOutputFileName.clear();
        packetTraceFileName.clear();
        packetRecordFileName.clear();
        packetReplayFileName.clear();
        help = false;
    }

    using ProgramArgs = std::vector<ArgSpec>;
    static bool showHelp(const char ** argv, const ProgramArgs &spec) {
        LOG_S_INFO << argv[0] << std::endl;
        for ( auto& flag : spec ) {
            std::stringstream ss;
            if (flag.flag) {
                ss << flag.flag << (flag.short_flag ? ", " : "");
            }
            if (flag.short_flag) {
                ss << flag.short_flag;
            }
            // Print flags column 30 chars wide, left justified
            LOG_S_INFO << " " << std::left << std::setw(30) << ss.str();
            // Print help if available, left justified
            if (flag.help) {
                LOG_S_INFO << flag.help;
            }
            LOG_S_INFO << std::endl;
        }
        return true;
    };

    bool ParseArgs(int argc, const char *argv[]) {
        ProgramArgs spec = {
            {"--help", nullptr, 0, "Show this help",
                [this](const char **argv, const ProgramArgs &a) {
                    showHelp(argv, a);
                    help = true;
                    return true;
                }},
            {"--logLevel", "-l", 1, "Set the log level: 0 none, 1 error, 2 warning, 3 info (default), 4 debug",
                [](const char **args, const ProgramArgs &a) {
                    char* end = nullptr;
                    const long level = strtol(args[0], &end, 10);
                    if ((end == args[0]) || (*end != '\0') ||
                        (level < static_cast<long>(LogLevel::LOG_NONE)) ||
                        (level > static_cast<long>(LogLevel::LOG_DEBUG))) {
                        LOG_S_ERROR << "Invalid log level \"" << args[0] << "\"" << std::endl;
                        return false;
                    }
                    Logger::instance().setLogLevel(static_cast<int>(level));
                    return true;
                }},
            {"--disableStrDemux", nullptr, 0, "Disable stream demuxing",
                [this](const char **, const ProgramArgs &a) {
                    enableStreamDemuxing = false;
                    return true;
                }},
            {"--codec", nullptr, 1, "Codec to use, if no stream auto-detect is in use",
                [this](const char **args, const ProgramArgs &a) {
                    if ((strcmp(args[0], "hevc") == 0) ||
                        (strcmp(args[0], "h265") == 0)) {
                        forceParserType = VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
                        return true;
                    } else if ((strcmp(args[0], "avc") == 0) ||
                               (strcmp(args[0], "h264") == 0)) {
                        forceParserType = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
                        return true;
                    } else if (strcmp(args[0], "av1") == 0) {
                        forceParserType = VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
                        return true;
                    } else if ((strcmp(args[0], "vp9") == 0)) {
                        forceParserType = VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
                        return true;
                    } else {
                        LOG_S_ERROR << "Invalid codec \"" << args[0] << "\"" << std::endl;
                        return false;
                    }
                }},
            {"--disableVsync", "-b", 0, "Disable vsync",
                [this](const char **args, const ProgramArgs &a) {
                    vsync = false;
                    return true;
                }},
            {"--initialWidth", "-w", 1, "Initial width of the video",
                [this](const char **args, const ProgramArgs &a) {
                    initialWidth = std::atoi(args[0]);
                    return true;
                }},
            {"--initialHeight", "-h", 1, "Initial height of the video",
                [this](const char **args, const ProgramArgs &a) {
                    initialHeight = std::atoi(args[0]);
                    return true;
                }},
            {"--initialBitdepth", nullptr, 1,
                "Initial bit depth of the video: 8, 10 or 12. Only consulted on the raw "
                "elementary-stream path (--disableStrDemux), where there is no container "
                "to read it from; the ffmpeg demuxer derives it from the stream instead.",
                [this](const char **args, const ProgramArgs &a) {
                    const int bitDepth = std::atoi(args[0]);
                    if ((bitDepth != 8) && (bitDepth != 10) && (bitDepth != 12)) {
                        LOG_ERROR("Invalid --initialBitdepth %d: must be 8, 10 or 12\n", bitDepth);
                        return false;
                    }
                    initialBitdepth = bitDepth;
                    return true;
                }},
            {"--initialChroma", nullptr, 1,
                "Initial chroma subsampling of the video: 400, 420, 422 or 444. Same scope "
                "as --initialBitdepth -- raw elementary streams only. Getting this wrong "
                "builds a video profile the driver will reject, so it must match the stream.",
                [this](const char **args, const ProgramArgs &a) {
                    const int chroma = std::atoi(args[0]);
                    if ((chroma != 400) && (chroma != 420) && (chroma != 422) && (chroma != 444)) {
                        LOG_ERROR("Invalid --initialChroma %d: must be 400, 420, 422 or 444\n", chroma);
                        return false;
                    }
                    initialChroma = chroma;
                    return true;
                }},
            {"--validate", "-v", 0, "Validate input bitstream",
                [this](const char **args, const ProgramArgs &a) {
                    validate = true;
                    return true;
                }},
            {"--verboseValidate", "-vv", 0,
                "Validate input bitstream and be verbose",
                [this](const char **args, const ProgramArgs &a) {
                    validate = true;
                    validateVerbose = true;
                    verbose = true;
                    return true;
                }},
            {"--verbose", nullptr, 0,
                "Be verbose",
                [this](const char **args, const ProgramArgs &a) {
                    verbose = true;
                    return true;
                }},
            {"--selectVideoWithComputeQueue", nullptr, 0,
                "Select a video queue that supports compute",
                [this](const char **args, const ProgramArgs &a) {
                    selectVideoWithComputeQueue = true;
                    return true;
                }},
            {"--noPresent", nullptr, 0,
                "Runs this program headless without presenting decode result to "
                "screen",
                [this](const char **args, const ProgramArgs &a) {
                    noPresent = true;
                    return true;
                }},
            {"--preferDistinctOutput", nullptr, 0,
                "Decode into output images distinct from the DPB pictures when the device "
                "reports both DPB_AND_OUTPUT_DISTINCT and DPB_AND_OUTPUT_COINCIDE; without the "
                "option the decoder takes COINCIDE. Tests the distinct output path",
                [this](const char **args, const ProgramArgs &a) {
                    preferDistinctOutput = true;
                    return true;
                }},
            {"--decodeSurfaces", nullptr, 1,
                "Decode into surfaces of a decode device instead of the frame buffer's images, and "
                "copy each picture into the frame buffer for display and output: implicit (surfaces "
                "the decoder creates per picture, each at its picture's size) or explicit (surfaces "
                "made with CreateSurfaces at the sequence's size, profile-independent where the "
                "device has VK_KHR_video_maintenance1) or imported (explicit surfaces exported as "
                "dma-bufs with a DRM format modifier and imported again). context decodes with a "
                "decode context of a decode device (IDecodeDevice::CreateContext) and no frame "
                "buffer: each picture is written into its implicit surface with no copy, and the "
                "display queue shows the surfaces; with --noPresent only. context-explicit is "
                "context with the player's own surfaces, as a VA-API client has: the player creates "
                "a surface per picture with CreateSurfaces, at the size the decoder gives, and the "
                "packets name them. Not with the compute filter",
                [this](const char **args, const ProgramArgs &a) {
                    if (strcmp(args[0], "implicit") == 0) {
                        decodeSurfaces = 1;
                    } else if (strcmp(args[0], "explicit") == 0) {
                        decodeSurfaces = 2;
                    } else if (strcmp(args[0], "imported") == 0) {
                        decodeSurfaces = 3;
                    } else if (strcmp(args[0], "context") == 0) {
                        decodeSurfaces = 4;
                    } else if (strcmp(args[0], "context-explicit") == 0) {
                        decodeSurfaces = 5;
                    } else {
                        std::cerr << "--decodeSurfaces takes implicit, explicit, imported, context or context-explicit"
                                  << std::endl;
                        return false;
                    }
                    return true;
                }},
            {"--contextDpb", nullptr, 0,
                "With --decodeSurfaces: keep the DPB in one array image, a layer per DPB slot, and "
                "copy each picture into its surface, as a device without separate reference images "
                "does",
                [this](const char **args, const ProgramArgs &a) {
                    contextDpb = true;
                    return true;
                }},
            {"--contextDestroyCheck", nullptr, 0,
                "With --decodeSurfaces context-explicit: at the end, destroy the decode context, then "
                "wait for and query every surface it decoded from another thread, and print the "
                "results",
                [this](const char **args, const ProgramArgs &a) {
                    contextDestroyCheck = true;
                    return true;
                }},
            {"--contextStressTest", nullptr, 1,
                "With --decodeSurfaces context or context-explicit: before the stream, run N cycles "
                "of a second decode context that is created, configured, configured again with a "
                "sequence update of another size and destroyed, while another thread submits "
                "transfer work on the same decode queue, and print the results",
                [this](const char **args, const ProgramArgs &a) {
                    contextStressIterations = static_cast<uint32_t>(std::atoi(args[0]));
                    return true;
                }},
            {"--contextConfigureAsVa", nullptr, 1,
                "With --decodeSurfaces context or context-explicit: configure the context as a VA-API "
                "client does: with the given number of DPB slots (0 for the client that does not "
                "know), no largest coded extent, and, for VP9 and AV1, a sequence update with the "
                "picture's size before each picture whose size differs from the last one configured",
                [this](const char **args, const ProgramArgs &a) {
                    contextConfigureAsVa = std::atoi(args[0]);
                    return contextConfigureAsVa >= 0;
                }},
            {"--contextForceRecreateAt", nullptr, 1,
                "With --decodeSurfaces context or context-explicit: before the N-th picture, configure "
                "the context with a sequence update larger than its session, which recreates the "
                "session; the pictures that reference a picture decoded before are refused. Prints "
                "the recreation and, at the end, the number of refused pictures",
                [this](const char **args, const ProgramArgs &a) {
                    contextForceRecreateAt = std::atoi(args[0]);
                    return contextForceRecreateAt >= 0;
                }},
            {"--surfaceSharing", nullptr, 0,
                "With --decodeSurfaces implicit, explicit, imported or context-explicit: create the "
                "surfaces shared (VK_SHARING_MODE_CONCURRENT) by every queue family of the device "
                "that decodes, encodes, computes or transfers",
                [this](const char **args, const ProgramArgs &a) {
                    surfaceSharing = true;
                    return true;
                }},
            {"--surfaceMemoryReport", nullptr, 0,
                "With --decodeSurfaces: before the stream, create NV12 and P010 surfaces at 1920x1088 "
                "and 3840x2160, exclusive to decode and shared as --surfaceSharing shares them, and "
                "print each image's memory requirements",
                [this](const char **args, const ProgramArgs &a) {
                    surfaceMemoryReport = true;
                    return true;
                }},
            {"--importDmaBuf", nullptr, 0,
                "With --decodeSurfaces imported: export and import the surfaces as dma-bufs with a DRM "
                "format modifier even where the device lists no video format with modifier tiling",
                [this](const char **args, const ProgramArgs &a) {
                    importDmaBuf = true;
                    return true;
                }},
            {"--surfaceAccessReader", nullptr, 0,
                "With --decodeSurfaces context-explicit and --surfaceSharing: another thread reads "
                "each decoded picture on a compute queue, as an encode session reads a surface, "
                "through IDecodeDevice::GetSurfaceAccess and SetSurfaceAccess, and writes every "
                "second picture back with the bytes it read, as an upload; the decodes that follow "
                "use the surfaces again. Prints the CRC of each picture it read and a summary",
                [this](const char **args, const ProgramArgs &a) {
                    surfaceAccessReader = true;
                    return true;
                }},
            {"--decodeSurfaceStatus", nullptr, 0,
                "With --decodeSurfaces: after each decode, wait for the surfaces it wrote and print "
                "what IDecodeDevice::QuerySurface reported before the wait, what WaitSurface "
                "returned, and the decode result and query status QuerySurface reports after it; "
                "at the end, the number of surfaces per query status. Each decode is waited for "
                "before the next is submitted",
                [this](const char **args, const ProgramArgs &a) {
                    decodeSurfaceStatus = true;
                    return true;
                }},
            {"--enableHwLoadBalancing", nullptr, 0,
                "Enable hardware load balancing by doing a round-robin through all "
                "available decode queues",
                [this](const char **args, const ProgramArgs &a) {
                    enableHwLoadBalancing = true;
                    return true;
                }},
            {"--syncTestBitstreamCopy", nullptr, 0,
                "Synchronization test between the transfer and the video decode work of the "
                "decode queue: every decode reads its bitstream from a copy that transfer "
                "commands make, over a poison fill, earlier in the same command buffer. "
                "Requires a decode queue family with VK_QUEUE_TRANSFER_BIT; check the "
                "per-frame CRCs against a run without this option",
                [this](const char **args, const ProgramArgs &a) {
                    syncTestBitstreamCopy = true;
                    return true;
                }},
            {"--syncTestGpuOnlyBitstream", nullptr, 0,
                "--syncTestBitstreamCopy, where only the transfer commands write the copy the "
                "decode reads: the host does not write it before the decode is recorded. "
                "Tests that the driver reads the bitstream when the decode executes",
                [this](const char **args, const ProgramArgs &a) {
                    syncTestBitstreamCopy = true;
                    syncTestGpuOnlyBitstream = true;
                    return true;
                }},
            {"--input", "-i", 1, "Input filename to decode",
                [this](const char **args, const ProgramArgs &a) {
                    videoFileName = args[0];
                    std::ifstream validVideoFileStream(videoFileName, std::ifstream::in);
                    return (bool)validVideoFileStream;
                }},
            {"--output", "-o", 1, "Output filename to dump raw video to",
                [this](const char **args, const ProgramArgs &a) {
                    outputFileName = args[0];
                    return true;
                }},
            {"--gpu", "-gpu", 1, "Index to Vulkan physical device to use",
                [this](const char **args, const ProgramArgs &a) {
                    gpuIndex = std::atoi(args[0]);
                    return true;
                }},
            {"--queueSize", nullptr, 1,
                "Size of decode operation in-flight before synchronizing for the "
                "result - only used with --noDisplay (when no presentation is enabled)",
                [this](const char **args, const ProgramArgs &a) {
                    decoderQueueSize = std::atoi(args[0]);
                    return true;
                }},
            {"--dumpTestReleaseDelayUs", nullptr, 1,
                "Test only: delay the release of each output frame with an odd display order "
                "by this many microseconds, so that a release out of display order shows up",
                [this](const char **args, const ProgramArgs &a) {
                    dumpTestReleaseDelayUs = std::atoi(args[0]);
                    return true;
                }},
            {"--dumpTestFlushDelayUs", nullptr, 1,
                "Test only: sleep this many microseconds in each flush of the output frame writes, "
                "while it holds the queue, whenever frames are still to be written",
                [this](const char **args, const ProgramArgs &a) {
                    dumpTestFlushDelayUs = std::atoi(args[0]);
                    return true;
                }},
            {"--dumpTestFailWait", nullptr, 1,
                "Test only: fail the GPU wait of the output frame with this display order, "
                "which is then not written",
                [this](const char **args, const ProgramArgs &a) {
                    dumpTestFailWaitDisplayOrder = std::atoll(args[0]);
                    return true;
                }},
            {"--dumpTestSkipDisplayOrder", nullptr, 1,
                "Test only: do not queue the output frame with this display order for writing, "
                "so that the writers wait for a display order that never comes",
                [this](const char **args, const ProgramArgs &a) {
                    dumpTestSkipDisplayOrder = std::atoll(args[0]);
                    return true;
                }},
            {"--dumpTestStopRelease", nullptr, 1,
                "Test only: from the output frame with this display order on, the writers "
                "release no frame, as an output consumer that stopped would",
                [this](const char **args, const ProgramArgs &a) {
                    dumpTestStopReleaseDisplayOrder = std::atoll(args[0]);
                    return true;
                }},
            {"--decodeImagesInFlight", nullptr, 1,
                "The number of decode images that are in-flight in addition to the DPB required",
                [this](const char **args, const ProgramArgs &a) {
                    numDecodeImagesInFlight = std::atoi(args[0]);
                    return true;
                }},
            {"--displayBackBufferSize", nullptr, 1,
                "Size of display back-buffers swapchain queue size",
                [this](const char **args, const ProgramArgs &a) {
                    backBufferCount = std::atoi(args[0]);
                    return true;
                }},
            {"--enablePostProcessFilter", nullptr, 1, "Enables post processing by running "
                "a compute shader on the decode output",
                [this](const char **args, const ProgramArgs &a) {
                    enablePostProcessFilter = std::atoi(args[0]);
                    return true;
                }},
            {"--loop", nullptr, 1,
                "Number of times the playback from input should be repeated",
                [this](const char **args, const ProgramArgs &a) {
                    loopCount = std::atoi(args[0]);
                    if (loopCount < 0) {
                        LOG_S_ERROR << "Loop count must not be negative" << std::endl;
                        return false;
                    }
                    return true;
                }},
            {"--maxFrameCount", "-c", 1,
                "Limit number of frames to be processed",
                [this](const char **args, const ProgramArgs &a) {
                    maxFrameCount = std::atoi(args[0]);
                    return true;
                }},
            {"--queueid", nullptr, 1, "Index of the decoder queue to be used",
                [this](const char **args, const ProgramArgs &a) {
                    queueId = std::atoi(args[0]);
                    LOG_S_INFO << queueId << std::endl;
                    if (queueId < 0) {
                        LOG_S_ERROR << "queueid must not be negative" << std::endl;
                        return false;
                    }
                    return true;
                }},
            {"--deviceID", "-deviceID", 1, "Hex ID of the device to be used",
                [this](const char **args, const ProgramArgs &a) {
                    char* end = nullptr;
                    unsigned long val = strtoul(args[0], &end, 16);
                    if (end == args[0] || *end != '\0') {
                        LOG_S_ERROR << "Invalid deviceID hex value: " << args[0] << std::endl;
                        return false;
                    }
                    deviceId = static_cast<int32_t>(val);
                    return true;
                }},
            {"--deviceUuid", "-deviceUuid", 1, "UUID HEX string of the device to be used",
                [this](const char **args, const ProgramArgs &a) {
                    size_t size = deviceUUID.StringToUUID(args[0]);
                    if (size != VK_UUID_SIZE) {
                        LOG_S_ERROR << "Invalid deviceUuid format used: " << args[0]
                                  << " with size: " << strlen(args[0])
                                  << std::endl;
                        LOG_S_ERROR << "deviceUuid must be represented by 16 hex (32 bytes) values."
                                  << std::endl;
                        return false;
                    }
                    return true;
                }},
            {"--noDeviceFallback", nullptr, 0, "Don't try other GPUs if first device doesn't meet requirements",
                [this](const char **args, const ProgramArgs &a) {
                    noDeviceFallback = true;
                    return true;
                }},
            {"--direct", nullptr, 0, "Direct to display mode",
                [this](const char **args, const ProgramArgs &a) {
                    directMode = true;
                    return true;
                }},
            {"--yuv", nullptr, 0, "Output raw YUV data",
                [this](const char **args, const ProgramArgs &a) {
                    outputy4m = false;
                    return true;
                }},
            {"--y4m", nullptr, 0, "Output to a Y4M container for easier loading by tools",
                [this](const char **args, const ProgramArgs &a) {
                    outputy4m = true;
                    return true;
                }},
            {"--crc", nullptr, 0, "Output a CRC for the entire stream",
                [this](const char **args, const ProgramArgs &a) {
                    outputcrc = true;
                    return true;
                }},
            {"--crcperframe", nullptr, 0, "Output a CRC for each frame",
                [this](const char **args, const ProgramArgs &a) {
                    outputcrcPerFrame = true;
                    return true;
                }},
            {"--crcoutfile", nullptr, 1, "Output file to store the CRC output into.",
                    [this](const char **args, const ProgramArgs &a) {
                    crcOutputFileName = args[0];
                    return true;
                }},
            {"--crcinit", nullptr, 1, "Initial value of the CRC separated by a comma, a set of CRCs can be specified with this commandline parameter",
                [this](const char **args, const ProgramArgs &a) {
                    // Find out the amount of CRCs that need to be calculated.
                    // Using this feature allows the CRC generator to create multiple CRCs for the same frame or stream where the seed of the CRCs is different.
                    // Usually this will just be 1 entry, but can be used if a 32bit integer CRC is causing hash collisions.
                    // Example
                    // --crcinit ffffffff,0,5,6 will produce 4 crc's per frame and 4 crc's for the stream. Where each CRC is different.
                    // --crcinit X,Y,Z,W -> CRC: X^,Y^,Z^,W^
                    // --crcinit X,Y -> CRC: X^,Y^
                    // --crcinit X -> CRC: X^
                    std::vector<uint32_t> crcInitValueTemp;
                    std::istringstream stream(args[0]);
                    std::string token;
                    while (std::getline(stream, token, ',')) {
                        char* tend = nullptr;
                        unsigned long initValue = strtoul(token.c_str(), &tend, 16);
                        if (tend == token.c_str() || *tend != '\0') {
                            LOG_S_ERROR << "Failed to parse the following initial CRC value:"
                                  << token << std::endl;
                            return false;
                        }
                        crcInitValueTemp.push_back(static_cast<uint32_t>(initValue));
                    }

                    crcInitValue = crcInitValueTemp;
                    return true;
                }},
            // Decoder service extensions (used by vk-decoder-instance)
            {"--remotePresent", nullptr, 1, "Stream decoded frames to external presenter",
                [this](const char **args, const ProgramArgs &a) {
                    remotePresent = args[0];
                    enableExternalConsumerExport = true;
                    return true;
                }},
            {"--presenterPath", nullptr, 1, "Path to vk-presenter-instance binary",
                [this](const char **args, const ProgramArgs &a) {
                    presenterPath = args[0];
                    return true;
                }},
            {"--debug", nullptr, 0, "Per-frame decode info",
                [this](const char **args, const ProgramArgs &a) {
                    return true;
                }},
            {"--headless", nullptr, 0, "No display window (decoder is always headless)",
                [this](const char **args, const ProgramArgs &a) {
                    noPresent = true;
                    return true;
                }},
            {"--inlineParams", nullptr, 0,
                "Use inline session parameters (requires driver support for VK_KHR_video_maintenance2)",
                [this](const char **, const ProgramArgs &) {
                    inlineSessionParameters = true;
                    return true;
                }},
            {"--packetTrace", nullptr, 1,
                "Write the packet trace: what the parser hands the decoder, as canonical text",
                [this](const char **args, const ProgramArgs &) {
                    packetTraceFileName = args[0];
                    return true;
                }},
            {"--packetRecord", nullptr, 1,
                "Write the packet record: every item the parser hands the decoder, for --packetReplay",
                [this](const char **args, const ProgramArgs &) {
                    packetRecordFileName = args[0];
                    return true;
                }},
            {"--packetReplay", nullptr, 1,
                "Decode from a packet record made with the same build and input instead of parsing the input",
                [this](const char **args, const ProgramArgs &) {
                    packetReplayFileName = args[0];
                    return true;
                }},
        };

        for (int i = 1; i < argc; i++) {
            auto flag = std::find_if(spec.begin(), spec.end(), [&](ArgSpec &a) {
                return (a.flag != nullptr && strcmp(argv[i], a.flag) == 0) ||
                (a.short_flag != nullptr && strcmp(argv[i], a.short_flag) == 0);
            });
            if (flag == spec.end()) {
                LOG_S_ERROR << "Unknown argument \"" << argv[i] << "\"" << std::endl;
                LOG_S_INFO << std::endl;
                showHelp(argv, spec);
                return false;
            }

            if (i + flag->numArgs >= argc) {
                LOG_S_ERROR << "Missing arguments for \"" << argv[i] << "\"" << std::endl;
                return false;
            }

            bool disableValueCheck = false;
            if (i + 1 < argc && strcmp(argv[i + 1], "--") == 0) {
                if (i + 1 + flag->numArgs >= argc) {
                    LOG_S_ERROR << "Missing arguments for \"" << argv[i] << "\"" << std::endl;
                    return false;
                }
                disableValueCheck = true;
                i++;
            }

            // Only allow values not starting with `-` unless prefixed with `-- ` (e.g. -i -- --inputfile-starting-with-minus)
            // This allows us to give better error messages as we don't expect any values to start with `-`
            if (!disableValueCheck) {
                for (int j = 1; j <= flag->numArgs; j++) {
                    if (argv[i + j][0] == '-') {
                        LOG_S_ERROR << "Invalid value \"" << argv[i + j] << "\" for \"" << argv[i] << "\" "
                            "(we don't allow values starting with `-` by default). You probably missed to "
                            "set a value for \"" << argv[i] << "\"." << std::endl;
                        LOG_S_ERROR << "Use \"-- " << argv[i + j] << "\" if you meant to set \"" << argv[i + j]
                            << "\" for \"" << argv[i] << "\"." << std::endl;
                        return false;
                    }
                }
            }

            bool result = flag->lambda(argv + i + 1, spec);
            if (!result) {
                return false;
            }

            i += flag->numArgs;
        }

        // Resolve the CRC request in case there is a --crcinit specified.
        if (((outputcrcPerFrame != 0) || (outputcrc != 0))) {
            if (crcInitValue.empty() != false) {
                if (outputFileName.empty() != false) {
                    LOG_S_ERROR << "Please specify -o if you intend to use CRC calculation, CRC calculation requires HOST accessible memory."
                                "Host accessible linear images requires an extra copy at the moment."
                                << std::endl;

                    return false;
                }

                crcInitValue.push_back(0);
            }
        }

        return true;
    }

    std::string crcOutputFileName;
    // The decode packet's trace, record and replay (vk_video_decoder/libs/VkVideoPacket).
    std::string packetTraceFileName;
    std::string packetRecordFileName;
    std::string packetReplayFileName;
    std::string appName;
    vk::DeviceUuidUtils deviceUUID;
    int initialWidth;
    int initialHeight;
    int initialBitdepth;
    int initialChroma;      // 400 | 420 | 422 | 444
    int videoWidth;
    int videoHeight;
    int queueCount;
    int32_t numDecodeImagesInFlight;
    int32_t numDecodeImagesToPreallocate;
    int32_t numBitstreamBuffersToPreallocate;
    int backBufferCount;
    int ticksPerSecond;
    int maxFrameCount;
    bool help;

    std::string videoFileName;
    std::string outputFileName;
    int gpuIndex;
    int loopCount;
    int queueId;
    VkVideoCodecOperationFlagBitsKHR forceParserType;
    std::vector<uint32_t> crcInitValue;
    uint32_t deviceId;
    uint32_t decoderQueueSize;
    uint32_t dumpTestReleaseDelayUs;
    int64_t dumpTestFailWaitDisplayOrder;
    uint32_t dumpTestFlushDelayUs;
    int64_t dumpTestSkipDisplayOrder;
    int64_t dumpTestStopReleaseDisplayOrder;
    int32_t enablePostProcessFilter;
    uint32_t enableStreamDemuxing : 1;
    uint32_t directMode : 1;
    uint32_t vsync : 1;
    uint32_t validate : 1;
    uint32_t validateVerbose : 1;
    uint32_t verbose : 1;
    uint32_t noPresent : 1;
    uint32_t enableHwLoadBalancing : 1;
    uint32_t syncTestBitstreamCopy : 1;
    uint32_t syncTestGpuOnlyBitstream : 1;
    uint32_t preferDistinctOutput : 1;
    // --decodeSurfaces: 0 the frame buffer's images, 1 implicit, 2 explicit, 3 imported surfaces,
    // 4 a decode context with no frame buffer, 5 that context with the player's own surfaces.
    uint32_t decodeSurfaces : 3;
    uint32_t contextDpb : 1;
    uint32_t decodeSurfaceStatus : 1;
    uint32_t contextDestroyCheck : 1;
    uint32_t contextStressIterations;
    int32_t contextConfigureAsVa;
    int32_t contextForceRecreateAt;
    bool surfaceSharing;
    bool surfaceMemoryReport;
    bool surfaceAccessReader;
    bool importDmaBuf;
    uint32_t selectVideoWithComputeQueue : 1;
    uint32_t noDeviceFallback : 1;
    uint32_t outputy4m : 1;
    uint32_t outputcrc : 1;
    uint32_t outputcrcPerFrame : 1;
    uint32_t enableExternalConsumerExport : 1;
    uint32_t exportPreferCompressed : 1;
    uint32_t exportPreferSmallestBlockHeight : 1;
    uint32_t inlineSessionParameters : 1;
    // Decoder service extensions
    std::string remotePresent;
    std::string presenterPath;
};

#endif /* _PROGRAMSETTINGS_H_ */
