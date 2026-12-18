/*
 * Copyright 2023 NVIDIA Corporation.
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

#include "VkVideoEncoder/VkEncoderConfig.h"
#include "VkVideoEncoder/VkEncoderConfigH264.h"
#include "VkVideoEncoder/VkEncoderConfigH265.h"
#include "VkVideoEncoder/VkEncoderConfigAV1.h"
#include "json/EncoderConfigJsonLoader.h"
#include "VkVideoCore/VulkanVideoCapabilities.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string>
#include <cstdlib>
#include <cmath>
#include <cerrno>
#include "Logger.h"

namespace {
    // The NVIDIA Adaptive Quantization map library (NVIDIA AQ map library) writes the map as
    // signed QP deltas, which only a delta map carries; an emphasis map holds unsigned
    // relative-importance values. The two cannot be combined, in either order of the options.
    const char* const kAqEmphasisMapError =
        "The NVIDIA AQ map library (--spatialAQStrength / --temporalAQStrength) writes signed QP "
        "deltas, which only a delta map carries; it cannot be combined with --qpMap emphasisMap, "
        "whose map holds unsigned importance values\n";

    // The NVIDIA AQ map library computes every frame's quantization map; a map file
    // (--qpMapFileName) would be a second source of the same map.
    const char* const kAqMapFileError =
        "The NVIDIA AQ map library (--spatialAQStrength / --temporalAQStrength) computes every "
        "frame's quantization map; it cannot be combined with --qpMapFileName\n";

    // The NVIDIA AQ map library analyzes the 2x2 subsampled luma the input compute filter
    // writes, on the filter's compute queue; a session without the filter has nothing to analyze.
    const char* const kAqNoComputeFilterError =
        "The NVIDIA AQ map library (--spatialAQStrength / --temporalAQStrength) analyzes the "
        "input compute filter's subsampled luma; this session has no input compute filter (a "
        "build with BUILD_ENCODER_COMPUTE_FILTER=OFF has none)\n";

#ifndef NV_AQ_GPU_LIB_SUPPORTED
    // The options of the NVIDIA AQ map library are recognized in every build, so that a build
    // without the library refuses them by name instead of passing them on as unknown options.
    const char* const kAqNotBuiltErrorFormat =
        "%s: this encoder is built without the NVIDIA Adaptive Quantization map library; "
        "its maps need a build with -DNV_AQ_GPU_LIB=<aq-vulkan source directory>\n";
#endif // !NV_AQ_GPU_LIB_SUPPORTED

    // A PARSE THAT CANNOT SILENTLY CHANGE THE NUMBER IT WAS GIVEN.
    //
    // Three ways the value the caller typed can differ from the value the
    // encoder runs with, all of which report success:
    //
    //   * NARROWING. static_cast<T> of a value too large for T keeps the low
    //     bits. Into a uint8_t, 256 is 0 and 300 is 44 -- and 0 is a sentinel
    //     in more than one of these fields, so the truncation does not even
    //     land on an obviously wrong number.
    //   * A NEGATIVE INTO AN UNSIGNED. strtoull accepts a leading '-' and
    //     wraps, so "-1" arrives as the largest value T can hold rather than
    //     as an error.
    //   * OVERFLOW. Past the range of the accumulator, strtoull/strtoll
    //     saturate and set ERANGE, which nothing was reading.
    //
    // Each is refused here instead. The check that the value survives its own
    // narrowing is what lets a caller keep parsing straight into a uint8_t
    // field: out-of-range input is rejected rather than folded.
    template<typename T>
    inline bool parseUint(const std::string& str, T& value) {
        if (str.empty()) return false;
        // "-1" IS AN ACCEPTED SPELLING, and means all bits set.
        //
        // It is the Video Codec SDK convention these fields inherit: an
        // infinite GOP length is UINT32_MAX -- see the json_config README and
        // the idrPeriod derivation in EncoderConfigH264 -- and -1 is how a
        // caller writes it without counting the f's. It yields the maximum
        // value of T, which is what the unchecked wrap produced, so every
        // command line that already used it means the same thing.
        //
        // NO OTHER NEGATIVE IS. Those are typos, and wrapping one silently is
        // how a mistyped bound becomes a four-billion-frame GOP that the
        // encoder honours without comment.
        if (str == "-1") {
            value = static_cast<T>(~0ull);
            return true;
        }
        // A '-' anywhere else is malformed for an unsigned field, including
        // one behind leading whitespace that strtoull would skip past.
        if (str.find('-') != std::string::npos) return false;
        errno = 0;
        char* end = nullptr;
        unsigned long long result = strtoull(str.c_str(), &end, 0);
        if (end != str.c_str() + str.size()) return false;
        if (errno == ERANGE) return false;
        const T narrowed = static_cast<T>(result);
        if (static_cast<unsigned long long>(narrowed) != result) return false;
        value = narrowed;
        return true;
    }

    template<typename T>
    inline bool parseInt(const std::string& str, T& value) {
        if (str.empty()) return false;
        errno = 0;
        char* end = nullptr;
        long long result = strtoll(str.c_str(), &end, 10);
        if (end != str.c_str() + str.size()) return false;
        if (errno == ERANGE) return false;
        const T narrowed = static_cast<T>(result);
        if (static_cast<long long>(narrowed) != result) return false;
        value = narrowed;
        return true;
    }

    inline bool parseFloat(const std::string& str, float& value) {
        if (str.empty()) return false;
        char* end = nullptr;
        double result = strtod(str.c_str(), &end);
        if (end == str.c_str()) return false;
        value = static_cast<float>(result);
        return true;
    }

    inline bool parseHex(const std::string& str, uint32_t& value) {
        if (str.empty()) return false;
        char* end = nullptr;
        unsigned long result = strtoul(str.c_str(), &end, 16);
        if (end == str.c_str()) return false;
        value = static_cast<uint32_t>(result);
        return true;
    }

    /** Comma-separated uint32 values (decimal or 0x hex). Whitespace around commas is allowed. */
    bool parseCommaSeparatedUint32s(const std::string& str, std::vector<uint32_t>& out)
    {
        out.clear();
        std::string token;
        for (size_t i = 0; i <= str.size(); ++i) {
            if (i == str.size() || str[i] == ',') {
                size_t start = 0;
                size_t end = token.size();
                while (start < end && std::isspace(static_cast<unsigned char>(token[start]))) {
                    start++;
                }
                while (end > start && std::isspace(static_cast<unsigned char>(token[end - 1]))) {
                    end--;
                }
                if (start < end) {
                    uint32_t v = 0;
                    if (!parseHex(token.substr(start, end - start), v)) {
                        return false;
                    }
                    out.push_back(v);
                }
                token.clear();
            } else {
                token += str[i];
            }
        }
        return !out.empty();
    }
}

// The default of --qpMapRateLimited applies to the maps of the NVIDIA AQ map library; a build
// without the library has only map files, which the default leaves exact.
#ifdef NV_AQ_GPU_LIB_SUPPORTED
#define QP_MAP_RATE_LIMITED_DEFAULT_HELP "-1: for the maps of the NVIDIA AQ map library, not for map files (default)"
#else
#define QP_MAP_RATE_LIMITED_DEFAULT_HELP "-1: not for map files (default)"
#endif

static void printHelp(VkVideoCodecOperationFlagBitsKHR codec)
{
    LOG_INFO("Usage : EncodeApp \n\
    -h, --help                      provides help\n\
    -i, --input                     .yuv Input YUV File Name (YUV420p 8bpp only) \n\
    -o, --output                    .264/5,ivf Output H264/5/AV1 File Name \n\
    -c, --codec                     <string> select codec type: avc (h264) or hevc (h265) or av1\n\
    --verbose                       verbose output\n\
    --psnr                          enable PSNR metrics (input vs reconstructed)\n\
    --gpuEncodeTiming               time each encode on the GPU (encode-queue timestamps)\n\
    --crcInit                       <list> comma-separated CRC32 seed uint32s (decimal or 0x hex), e.g. 0xFFFFFFFF,0\n\
    --noDeviceFallback                        : don't try other GPUs if first device doesn't meet requirements \n\
    --encoderConfig                 <path>    : load base config from JSON (CLI overrides; its codec selects the codec without --codec); see json_config/encoder_config.schema.json\n\
    -l, --logLevel                  <integer> : select the log level: 0 none, 1 error, 2 warning, 3 info (default), 4 debug\n\
    --dpbMode                       <string>  : select DPB mode: layered, separate\n\
    --inputWidth                    <integer> : Input Width \n\
    --inputHeight                   <integer> : Input Height \n\
    --inputNumPlanes                <integer> : Number of planes \n\
    --inputChromaSubsampling        <string>  : Chromat subsapling to use, default 420 \n\
    --inputLumaPlanePitch           <integer> : Pitch for Luma plane \n\
    --inputBpp                      <integer> : Bits per pixel, default 8 \n\
    --msbShift                      <integer> : Shift the input plane pixels to the left when bpp > 8. Default is detected \n\
                                                from the data: right-aligned samples (yuv420p10le) get 16 - inputBpp, \n\
                                                already-left-aligned samples (P010/P210/P410) get 0. \n\
    --preferPackedYcbcr                none :   Prefer the packed 4:4:4 encode-source format (AYUV / Y410) when the driver \n\
                                                advertises both it and the 2-plane form for the profile. The driver lists \n\
                                                the 2-plane form first, so without this packed 4:4:4 is only reachable by \n\
                                                feeding an already-packed input file. The compute filter converts from any \n\
                                                input format and plane layout, so this works with any source. Ignored on \n\
                                                profiles with no packed form (4:2:0, 4:2:2). \n\
    --startFrame                    <integer> : Start Frame Number to be Encoded \n\
    --numFrames                     <integer> : End Frame Number to be Encoded \n\
    --repeatInputFrames                none :   Repeat the input file frame'ss sequence by reseting the the stream to the beginning \n\
                                                when the file ends. The numFrames parameter in this case can be higher than \n\
                                                the max frames contained in the file.\n\
    --syncTestBitstreamCopy            none :   Synchronization test between the transfer and the video encode work of \n\
                                                the encode queue: transfer commands fill each encode's bitstream range \n\
                                                with poison before the encode and copy the encoded bitstream back after \n\
                                                it, in the same command buffer. Every copy is checked against the \n\
                                                bitstream; check the output itself against a run without this option. \n\
                                                Requires an encode queue family with VK_QUEUE_TRANSFER_BIT.\n\
    --encodeOffsetX                 <integer> : Encoded offset X \n\
    --encodeOffsetY                 <integer> : Encoded offset Y \n\
    --encodeWidth                   <integer> : Encoded width \n\
    --encodeHeight                  <integer> : Encoded height \n\
    --encodeMaxWidth                <integer> : Encoded max width - the maximum content width supported. Used with content resize.\n\
    --encodeMaxHeight               <integer> : Encoded max height - the maximum content height supported. Used with content resize. \n\
    --minQp                         <integer> : Minimum QP value in the range [0, 51] \n\
    --maxQp                         <integer> : Maximum QP value in the range [0, 51] \n\
    --qpMap                         <string>  : select quantization map type : deltaQpMap or emphasisMap \n\
    --qpMapFileName                 <string>  : quantization map file name \n\
    --qpMapRateLimited              <integer> : Mark the delta maps rate-limited, so rate control keeps\n\
                                        the bitrate (VK_NV_video_encode_rate_limited_quantization_map).\n"
    "                                        " QP_MAP_RATE_LIMITED_DEFAULT_HELP "\n\
                                         0: never; 1: always, where the profile limits a delta sign\n\
    --gopFrameCount                 <integer> : Number of frames in the GOP; by default the device's\n\
                                                preferred value, or, when the device states none,\n\
                                                the codec's default (H.264 30, H.265 16, AV1 60).\n\
                                                -1 requests an INFINITE GOP: the count is set to\n\
                                                UINT32_MAX, so the sequence opens with an IDR and\n\
                                                no second one is emitted. 0 leaves the length to\n\
                                                that default.\n\
    --idrPeriod                     <integer> : Number of frames between two IDR frames; by default the\n\
                                                device's preferred value.\n\
                                                -1 requests an INFINITE IDR period (UINT32_MAX):\n\
                                                no periodic IDR is emitted after the first. 0 leaves\n\
                                                the period to the device's preferred value.\n\
    --consecutiveBFrameCount        <integer> : Number of consecutive B frame count in a GOP \n\
    --nonReferencePFramePeriod      <integer> : Without B frames, make every Nth P frame of a GOP a non-reference picture (0: none) \n\
    --pictureRowColReplication      <auto|0|1|2> : Padding of the input and downsampled pictures past their coded extent: 1\n\
                                                replicates the last row and column into it, 2 one row and column, 0 leaves it;\n\
                                                auto (default) replicates where the implementation reports it reads the padding\n\
                                                as it is in the image (VK_NV_video_encode_downsampled_pictures), and\n\
                                                always without that extension\n\
    --temporalLayerCount            <integer> : Count of temporal layer \n\
    --closedGop                       none    : Close the Gop, default open\n\
    --qualityLevel                  <integer> : Select quality level \n\
    --usageHints                    <string> : Select encode usage hints \n\
                                        default, transcoding, streaming, recording, conferencing \n\
    --contentHints                  <string> : Select encode content hints \n\
                                        default, camera, desktop, rendered \n\
    --tuningMode                    <string> : Select tuning mode \n\
                                        default, highquality, lowlatency, ultralowlatency, lossless \n\
    --rateControlMode               <integer> or <string>: select different rate control modes: \n\
                                        default(0), disabled(1), cbr(2), vbr(4)\n\
    --averageBitrate                <integer> : Target bitrate in bits/sec for cbr/vbr RC modes\n\
                                        (e.g., 5000000 for 5 Mbps, 15000000 for 15 Mbps)\n\
    --maxBitrate                    <integer> : Peak bitrate in bits/sec for cbr/vbr RC modes\n\
    --vbvBufferSize                 <integer> : Size in bits of the VBV / HRD buffer for cbr/vbr RC modes\n\
    --downsampledPictures           <integer> : Supply 2x2 downsampled pictures to the encoder\n\
                                        (VK_NV_video_encode_downsampled_pictures), for tuning\n\
                                        profiles that use them (ultra-low-latency on some implementations).\n\
                                        -1: when the profile supports and prefers them (default)\n\
                                         0: never; 1: always, exit as unsupported if they cannot be used\n\
    --downsampledReferenceSource    <implementation|none> : downsampled reference pictures that the\n\
                                        implementation keeps with the DPB pictures (default;\n\
                                        \"reconstruction\" is accepted for it), or none\n\
    --qpI                           <integer> : QP or QIndex (for AV1) used for I-frames when RC disabled\n\
    --qpP                           <integer> : QP or QIndex (for AV1) used for P-frames when RC disabled\n\
    --qpB                           <integer> : QP or QIndex (for AV1) used for B-frames when RC disabled\n\
    --disableEncodeParameterOptimizations     : Disables encode parameter optimization flag bit in VkVideoSessionCreateFlagsKHR \n\
                                                when creating a video session\n\
    --deviceID                      <hexadec> : deviceID to be used, \n\
    --deviceUuid                    <string>  : deviceUuid to be used \n\
    --enableHwLoadBalancing                   : enables HW load balancing using multiple encoder devices when available \n\
    --drmFormatModifierIndex          <integer> : Use DRM format modifier at given index from non-linear modifier list.\n\
                                        Queries modifiers with VIDEO_ENCODE_SRC usage, skips LINEAR (mod=0x0).\n\
                                        -1 = disabled (default OPTIMAL), 0..N = pick by index.\n\
    --enableDebugEncoderInputDisplay  none    : Testing only - enable presenting to the display the frames input to the encoder\n\
    --stopEncodeOnDisplayClose        none    : With the input display, closing its window or pressing Esc stops the\n\
                                        encode: the frames already given to the encoder are finished, and the\n\
                                        run exits with code 130. Without it the encode continues to the end.\n\
    --testOutOfOrderRecording                 : Testing only - enable testing for out-of-order-recording\n\
    --linearEncodeInput                       : Linear (VK_IMAGE_TILING_LINEAR) encode input images, which the\n\
                                        video format properties must report for VIDEO_ENCODE_SRC\n\
    --intraRefreshCycleDuration     <integer> : Duration of (number of frames in) an intra-refresh cycle\n\
    --intraRefreshMode              <string>  : Intra-refresh mode to be used\n\
                                        picpartition, blockrows, blockcolumns, blocks\n\
    --testIntraRefreshMidway        <integer> : Index at which an intra-refresh cycle is to be interrupted.\n\
                                        This is for testing purposes only. Allowed values for this option\n\
                                        are such that 0 <= index < intraRefreshCycleDuration .\n\
                                        A value of 0 is a no-op; for other values, a new intra-refresh\n\
                                        cycle will start `index` frames into an existing intra-refresh\n\
                                        cycle and a complete cycle will be finished. This results in\n\
                                        a fully intra-refreshed frame being available after every\n\
                                        `intraRefreshCycleDuration + index` frames.\n\
    --testSkipIntraRefreshStart     <integer> : Index at which an intra-refresh cycle should start.\n\
                                        This is for testing purposes only. Allowed values for this option\n\
                                        are such that 0 <= index < intraRefreshCycleDuration .\n\
                                        A value of 0 is a no-op; for other values, a new intra-refresh\n\
                                        cycle will start with an intra-refresh index of `index` and\n\
                                        will run to completion. This will be followed by a full\n\
                                        intra-refresh cycle. This results in a fully intra-refreshed frame\n\
                                        being available after every `intraRefreshCycleDuration + index` frames.\n");

#ifdef NV_AQ_GPU_LIB_SUPPORTED
    LOG_INFO("\
    --spatialAQStrength             <float>   : Spatial AQ strength in range [-1.0, 1.0]\n\
                                        < -1.0 = disabled (default: -2.0)\n\
                                        0.0 = default/neutral strength\n\
                                        -1.0 = minimum, 1.0 = maximum\n\
                                        If >= -1.0, spatial AQ is enabled\n\
                                        In combined mode, ratio determines mix\n\
    --temporalAQStrength            <float>   : Temporal AQ strength in range [-1.0, 1.0]\n\
                                        < -1.0 = disabled (default: -2.0)\n\
                                        0.0 = default/neutral strength\n\
                                        -1.0 = minimum, 1.0 = maximum\n\
                                        If >= -1.0, temporal AQ is enabled\n\
                                        In combined mode, ratio determines mix\n\
    --aqDumpDir                      <string>  : Directory for AQ dump files (QP delta maps,\n\
                                        costs, logs); without it the library dumps nothing.\n\
                                        The dumps do not overwrite files: use an empty directory\n");
#else // NV_AQ_GPU_LIB_SUPPORTED
    // The option names are left out: test scripts detect a build with the library by finding
    // them in this text.
    LOG_INFO("\
    The options of the NVIDIA Adaptive Quantization map library are not available: this encoder\n\
    is built without the library (-DNV_AQ_GPU_LIB=<aq-vulkan source directory>).\n");
#endif // NV_AQ_GPU_LIB_SUPPORTED

    if ((codec == VK_VIDEO_CODEC_OPERATION_NONE_KHR) || (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR)) {
        LOG_INFO("\nH264 specific arguments:\n\
        --slices                        <integer> : Number of slices to divide the picture into\n\
        --maxNumRefFrames               <integer> : Reference frames the DPB keeps (max_num_ref_frames),\n\
                                        1 to 16; the level is chosen to hold them. Default: the\n\
                                        device's preferred L0 + L1 reference counts\n");
    }

    if ((codec == VK_VIDEO_CODEC_OPERATION_NONE_KHR) || (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR)) {
        LOG_INFO("\nH265 specific arguments:\n\
        --slices                        <integer> : Number of slices to divide the picture into\n");
    }

    if ((codec == VK_VIDEO_CODEC_OPERATION_NONE_KHR) || (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR)) {
        LOG_INFO("\nAV1 specific arguments:\n\
        --tiles                         Enable tile configuration\n\
        --params                        Enable custom tile configuration when followed by --tiles option\n\
                                        Otherwise default tile configuration will be used\n\
                                        Following tile paramers must be followed in order with this option\n\
                                        <uniform_tile_spacing_flag> <TileCols> [tileWidthInSbsMinus1[0] ...]\n\
                                        <TileRows> [tileHeightInSbsMinus1[0] ...] <context_update_tile_id>\n\
                                        Eg: 1. \"--tiles --params 0   5  3 3 3 3 3   3  2 4 3  2\"\n\
                                            2. \"--tiles --params 1   5              3         2\"\n\
                                            3. \"--tiles\"\n\n\
        --quant                         Enable quant configuration\n\
        --params                        Enable custom quant configuration when followed by --quant option\n\
                                        Otherwise default quant configuration will be used\n\
                                        Following quant parameters must be followed in order with this option\n\
                                        <base_q_idx> <DeltaQYDc> <DeltaQUDc> <DeltaQUAc> <diff_uv_delta [\n\
                                            <DeltaQVDc> <DeltaQVAc>]> <using_qmatrix [<qm_y> <qm_u> [qm_v]]>\n\
                                        Eg: 1. \"--quant --params 92   -1  2 -2   1  -1 0   1   2 4 3\"\n\
                                            2. \"--quant --params 92   -1  2 -2   0         0\"\n\
                                            3. \"--quant\"\n\n\
        --lf                            Enable loop filter configuration\n\
        --params                        Enable custom loop filter configuration when followed by --lf option\n\
                                        Otherwise default loop filter configuration will be used\n\
                                        Following loop filter parameters must be followed in order with this option\n\
                                        <level0> <level1> [<leve2> <level3>] <sharpness> <delta_enabled [<delta_update\n\
                                            [<update_ref_delta> <ref_deltas[0] ... ref_deltas[7]> <update_mode_delta>\n\
                                            <mode_deltas[0]< <mode_deltas[1]>] >]\n\
                                        Eg: 1. \"--lf --params 10 11 12 13   5  1  1  255  1 2 -1 2 1 2 -1 2   3  -1 1\"\n\
                                            2. \"--lf --params 10 11 12 13   5  1  0\"\n\
                                            3. \"--lf --params 10 11 12 13   5  0\"\n\
                                            4. \"--lf --params  0  0         5  0\"\n\
                                            5. \"--lf\"\n\n\
        --cdef                          [0|1] CDEF, on by default; 0 turns it off\n\
        --params                        Enable custom CDEF configuration when followed by --cdef option\n\
                                        Otherwise the default CDEF configuration is used: luma primary\n\
                                        strengths 0 and 4 at quality levels 0 and 1, 0, 2, 4 and 9 at the others\n\
                                        Following CDEF parameters must be followed in order with this option\n\
                                        <damping_minus_3> <bits> <y_pri[0]> <y_sec[0]> <uv_pri[0]> <uv_sec[0]> ...\n\
                                        Eg: 1. \"--cdef --params 3  2  1 2 9 1   2 3 7 3   3 1 4 2   4 0 3 2\"\n\
                                            2. \"--cdef --params 3  0  1 2 9 1\"\n\
                                            3. \"--cdef\"\n\
        --lr                            [0|1] Loop restoration filter, on by default except at quality\n\
                                        level 0; 0 turns it off, --lr or 1 turns it on at every level\n\
        --params                        Enable custom loop restoration filter configuration when followed by --lr option\n\
                                        Otherwise the default loop restoration filter configuration is used\n\
                                        Following loop restoration parameters must be followed in order with this option\n\
                                        <type[0]> <type[1]> <type[2]> <size[0]> <size[1]> <size[2]>\n\
                                        Eg: 1. \"--lr --params 2 2 2   1 1 1\"\n\
                                            2. \"--lr\"\n\
        --profile                       <integer> or <string>: select different encoding profile: \n\
                                        main(0), high(1), professional(2)\n");
        }
}

bool EncoderConfig::TuningModeFromName(std::string name, VkVideoEncodeTuningModeKHR& tuningMode)
{
    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return std::tolower(c); });
    if (name == "default") {
        tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_DEFAULT_KHR;
    } else if (name == "highquality") {
        tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR;
    } else if (name == "lowlatency") {
        tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_LOW_LATENCY_KHR;
    } else if (name == "ultralowlatency") {
        tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_ULTRA_LOW_LATENCY_KHR;
    } else if (name == "lossless") {
        tuningMode = VK_VIDEO_ENCODE_TUNING_MODE_LOSSLESS_KHR;
    } else {
        return false;
    }
    return true;
}

int EncoderConfig::LoadFromJsonFile(const char* path)
{
#if defined(VK_VIDEO_ENCODER_SKIP_JSON_CONFIG)
    // JSON-config support is compiled out by this build (it
    // avoids pulling in simdjson + EncoderConfigJsonLoader.cpp
    // for a feature only the command line uses). Callers go
    // through ParseArguments, which checks the return value, so
    // -1 surfaces as a clean parse failure.
    (void)path;
    return -1;
#else
    return LoadEncoderConfigFromJson(path, this);
#endif
}

int EncoderConfig::ReadCodecFromJsonFile(const char* path, VkVideoCodecOperationFlagBitsKHR& codec)
{
    codec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
#if defined(VK_VIDEO_ENCODER_SKIP_JSON_CONFIG)
    (void)path;
    return -1;
#else
    return ReadEncoderCodecFromJson(path, &codec);
#endif
}

int EncoderConfig::ParseArguments(int argc, const char *argv[])
{
    int argcount = 0;
    std::vector<const char*> arglist;
    std::vector<std::string> args(argv, argv + argc);

    appName = args[0];

    // Double argument list handling to have the log level ready during the argument parsing.
    for (int32_t i = 1; i < argc; i++) {
        if (args[i] == "-l" || args[i] == "--logLevel") {
            uint32_t logLevel = 0;
            if ((++i >= argc) || (sscanf(args[i].c_str(), "%u", &logLevel) != 1)) {
                LOG_ERROR_CONFIG ( "invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            Logger::instance().setLogLevel(logLevel);
        }
    }

    const auto lambdaToLower = [](unsigned char c) { return std::tolower(c); };

    // --encoderConfig gives the base configuration, which every other option overrides wherever it
    // stands on the command line: each file loads, in order, before the other options are read.
    for (int32_t i = 1; i < argc; i++) {
        if (args[i] == "--encoderConfig") {
            if (i + 1 >= argc) {
                LOG_ERROR("--encoderConfig requires a path\n");
                return -1;
            }
            if (LoadFromJsonFile(args[i + 1].c_str()) != 0) return -1;
            i++; // skip path argument (for loop will increment i again)
        }
    }

    for (int32_t i = 1; i < argc; i++) {
        if (args[i] == "--encoderConfig") {
            i++; // loaded above
            continue;
        }
        if (args[i] == "-i" || args[i] == "--input") {
            if (++i >= argc) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            size_t fileSize = inputFileHandler.SetFileName(args[i].c_str());
            if (fileSize <= 0) {
                return (int)fileSize;
            }
            if (inputFileHandler.ParseY4mHeader(&input.width, &input.height, &frameRateNumerator, &frameRateDenominator)) {
                if (verbose) {
                    LOG_INFO("Y4M file detected: width %d height %d\n", input.width, input.height);
                }
            }
        } else if (args[i] == "-o" || args[i] == "--output") {
            if (++i >= argc) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            size_t fileSize = outputFileHandler.SetFileName(args[i].c_str());
            if (fileSize <= 0) {
                return (int)fileSize;
            }
        } else if (args[i] == "--disableFileOutput") {
            // In-memory bitstream capture: the encoded bytes are returned to
            // the caller and NO bitstream file is written, including the
            // default out.264 / out.265 / out.ivf. This is the command-line
            // spelling of EncoderConfig::disableFileOutput; an embedding host
            // sets the field instead. Either way FinalizeConfig() reads it
            // before deciding whether to open the default output, so the two
            // routes reach the same answer.
            //
            // Not a flush and not a completion signal: which frames are ready
            // is reported the same way in both modes. This decides only where
            // the bytes go -- to the caller, or additionally to a file.
            //
            // Combining it with -o still writes no file: capture wins. A
            // sandboxed process that cannot touch the filesystem needs a mode
            // in which no path is opened at all rather than one it must
            // remember not to name.
            disableFileOutput = true;
        } else if (args[i] == "-h" || args[i] == "--help") {
            printHelp(codec);
            return -1;
        } else if (args[i] == "-c" || args[i] == "--codec") {
            std::string codec_ = args[i + 1];
            if (codec_ == "avc" || codec_== "h264") {
                codec = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
            } else if (codec_ == "hevc" || codec_== "h265") {
                codec = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
            } else if (codec_ == "av1") {
                codec = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
            } else {
                // Invalid codec
                LOG_ERROR("Invalid codec: %s\n", codec_.c_str());
                return -1;
            }
            if (verbose) {
                LOG_INFO("Selected codec: %s\n", codec_.c_str());
            }
            i++; // Skip the next argument since it's the codec value
        } else if (args[i] == "-l" || args[i] == "--logLevel") {
            uint32_t logLevel = 0;
            if ((++i >= argc) || (sscanf(args[i].c_str(), "%u", &logLevel) != 1)) {
                LOG_ERROR_CONFIG("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            Logger::instance().setLogLevel(logLevel);
        } else if (args[i] == "--dpbMode") {
            std::string dpbMode = args[i + 1];
            if (dpbMode == "separate") {
                useDpbArray = false;
            } else if (dpbMode == "layered") {
                useDpbArray = true;
            } else {
                // Invalid codec
                LOG_ERROR("Invalid DPB mode: %s\n", dpbMode.c_str());
                return -1;
            }
            if (verbose) {
                LOG_INFO("Selected DPB mode: %s\n", dpbMode.c_str());
            }
            i++; // Skip the next argument since it's the dpbMode value
        } else if (args[i] == "--inputWidth") {
            if ((++i >= argc) || !parseUint(args[i], input.width)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--inputHeight") {
            if ((++i >= argc) || !parseUint(args[i], input.height)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--inputNumPlanes") {
            if ((++i >= argc) || !parseUint(args[i], input.numPlanes)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            // 1 = packed/interleaved single plane (AYUV, Y410 -- 4:4:4 only),
            // 2 = semi-planar, 3 = planar.
            if ((input.numPlanes < 1) || (input.numPlanes > 3)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                LOG_ERROR("Supported number of planes are 1 (packed 4:4:4), 2 or 3\n");
                // Reject rather than merely diagnose: an out-of-range plane count that
                // reaches VerifyInputs indexes planeLayouts[] past its end.
                return -1;
            }
        } else if (args[i] == "--inputChromaSubsampling") {
            std::string chromeSubsampling = args[i + 1];
            if (chromeSubsampling== "400") {
                input.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_MONOCHROME_BIT_KHR;
            } else if (chromeSubsampling== "420") {
                input.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
            } else if (chromeSubsampling== "422") {
                input.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR;
            } else if (chromeSubsampling == "444") {
                input.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
            } else {
                // Invalid chromeSubsampling
                LOG_ERROR("Invalid chromeSubsampling: %s\nValid string values are 400, 420, 422, 444 \n", chromeSubsampling.c_str());
                return -1;
            }
            i++; // Skip the next argument since it's the chromeSubsampling value
        }  else if (args[i] == "--inputLumaPlanePitch") {
            uint64_t rowPitch = 0;
            if ((++i >= argc) || !parseUint(args[i], rowPitch)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            input.planeLayouts[0].rowPitch = rowPitch;
        }  else if (args[i] == "--inputBpp") {
            if ((++i >= argc) || !parseUint(args[i], input.bpp)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        }  else if (args[i] == "--msbShift") {
            uint8_t msbShiftVal = 0;
            if ((++i >= argc) || !parseUint(args[i], msbShiftVal)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            input.msbShift = static_cast<int8_t>(msbShiftVal);
        } else if (args[i] == "--preferPackedYcbcr") {
            preferPackedYcbcr = true;
        } else if (args[i] == "--startFrame") {
            if (++i >= argc || !parseUint(args[i], startFrame)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--numFrames") {
            if (++i >= argc || !parseUint(args[i], numFrames)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--repeatInputFrames") {
            repeatInputFrames = true;
        } else if (args[i] == "--syncTestBitstreamCopy") {
            syncTestBitstreamCopy = true;
        } else if (args[i] == "--encodeOffsetX") {
            if ((++i >= argc) || !parseUint(args[i], encodeOffsetX)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--encodeOffsetY") {
            if ((++i >= argc) || !parseUint(args[i], encodeOffsetY)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--encodeWidth") {
            if ((++i >= argc) || !parseUint(args[i], encodeWidth)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--encodeHeight") {
            if ((++i >= argc) || !parseUint(args[i], encodeHeight)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--encodeMaxWidth") {
            if ((++i >= argc) || !parseUint(args[i], encodeMaxWidth)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--encodeMaxHeight") {
            if ((++i >= argc) || !parseUint(args[i], encodeMaxHeight)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--minQp") {
            if (++i >= argc || !parseInt(args[i], minQp)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            minQpSet = 1;
        } else if (args[i] == "--maxQp") {
            if (++i >= argc || !parseInt(args[i], maxQp)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            maxQpSet = 1;
        // GOP structure
        } else if (args[i] == "--gopFrameCount") {
            // Parsed at the width the GOP structure stores it. parseUint
            // casts without a range check, so a narrower local truncates
            // silently while still reporting success: 300 arrives as 44, and
            // 256 as 0 -- which the codec configs read as
            // ZERO_GOP_FRAME_COUNT and replace with the device's preferred
            // count. Both give the caller a GOP it did not ask for and is
            // never told about.
            //
            // Zero stays legal here: it IS that sentinel, and asking for the
            // device's preference is a request like any other.
            uint32_t gopFrameCount = EncoderConfig::DEFAULT_GOP_FRAME_COUNT;
            if (++i >= argc || !parseUint(args[i], gopFrameCount)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            gopStructure.SetGopFrameCount(gopFrameCount);
            if (verbose) {
                LOG_INFO("Selected gopFrameCount: %u\n", gopFrameCount);
            }
        } else if (args[i] == "--idrPeriod") {
            // Unsigned, because SetIdrPeriod stores it unsigned. Read as a
            // signed value it took every negative, and the conversion at the
            // setter turned each one into a period so large that no periodic
            // IDR is ever emitted -- so a mistyped -5 asked for an infinite
            // IDR period and got it. Parsed here at the width and signedness
            // the field actually has, -1 keeps its meaning (all bits set,
            // infinite) and other negatives are refused.
            uint32_t idrPeriod = EncoderConfig::DEFAULT_GOP_IDR_PERIOD;
            if (++i >= argc || !parseUint(args[i], idrPeriod)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            gopStructure.SetIdrPeriod(idrPeriod);
            if (verbose) {
                LOG_INFO("Selected idrPeriod: %u\n", idrPeriod);
            }
        } else if (args[i] == "--consecutiveBFrameCount") {
            uint8_t consecutiveBFrameCount = EncoderConfig::DEFAULT_CONSECUTIVE_B_FRAME_COUNT;
            if (++i >= argc || !parseUint(args[i], consecutiveBFrameCount)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            gopStructure.SetConsecutiveBFrameCount(consecutiveBFrameCount);
            if (verbose) {
                LOG_INFO("Selected consecutiveBFrameCount: %u\n",
                       (unsigned)consecutiveBFrameCount);
            }
        } else if (args[i] == "--pictureRowColReplication") {
            uint32_t replication = 3;
            if ((++i >= argc) ||
                ((args[i] != "auto") && (!parseUint(args[i], replication) || (replication > 2)))) {
                LOG_ERROR("invalid parameter for %s: expected auto, 0, 1 or 2\n", args[i - 1].c_str());
                return -1;
            }
            enablePictureRowColReplication = replication;
        } else if (args[i] == "--nonReferencePFramePeriod") {
            uint32_t nonReferencePFramePeriod = 0;
            if (++i >= argc || !parseUint(args[i], nonReferencePFramePeriod)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            gopStructure.SetNonReferencePFramePeriod(nonReferencePFramePeriod);
        } else if (args[i] == "--temporalLayerCount") {
            uint8_t temporalLayerCount = EncoderConfig::DEFAULT_TEMPORAL_LAYER_COUNT;
            if (++i >= argc || !parseUint(args[i], temporalLayerCount)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            gopStructure.SetTemporalLayerCount(temporalLayerCount);
            if (verbose) {
                LOG_INFO("Selected temporalLayerCount: %u\n",
                       (unsigned)temporalLayerCount);
            }
        } else if (args[i] == "--closedGop") {
            gopStructure.SetClosedGop();
        } else if (args[i] == "--qualityLevel") {
            if (++i >= argc || !parseUint(args[i], qualityLevel)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--usageHints") {
            if (++i >= argc) {
                LOG_ERROR("Invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            std::string encodeUsageStr = argv[i];
            std::transform(encodeUsageStr.begin(), encodeUsageStr.end(), encodeUsageStr.begin(), lambdaToLower);
            if (encodeUsageStr == "default") {
                encodeUsageHints = VK_VIDEO_ENCODE_USAGE_DEFAULT_KHR;
            } else if (encodeUsageStr == "transcoding") {
                encodeUsageHints = VK_VIDEO_ENCODE_USAGE_TRANSCODING_BIT_KHR;
            } else if (encodeUsageStr == "streaming") {
                encodeUsageHints = VK_VIDEO_ENCODE_USAGE_STREAMING_BIT_KHR;
            } else if (encodeUsageStr == "recording") {
                encodeUsageHints = VK_VIDEO_ENCODE_USAGE_RECORDING_BIT_KHR;
            } else if (encodeUsageStr == "conferencing") {
                encodeUsageHints = VK_VIDEO_ENCODE_USAGE_CONFERENCING_BIT_KHR;
            } else {
                LOG_ERROR("Invalid encodeUsage: %s\n", encodeUsageStr.c_str());
                return -1;
            }
        } else if (args[i] == "--contentHints") {
            if (++i >= argc) {
                LOG_ERROR("Invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            std::string encodeContentStr = argv[i];
            std::transform(encodeContentStr.begin(), encodeContentStr.end(), encodeContentStr.begin(), lambdaToLower);
            if (encodeContentStr == "default") {
                encodeContentHints = VK_VIDEO_ENCODE_CONTENT_DEFAULT_KHR;
            } else if (encodeContentStr == "camera") {
                encodeContentHints = VK_VIDEO_ENCODE_CONTENT_CAMERA_BIT_KHR;
            } else if (encodeContentStr == "desktop") {
                encodeContentHints = VK_VIDEO_ENCODE_CONTENT_DESKTOP_BIT_KHR;
            } else if (encodeContentStr == "rendered") {
                encodeContentHints = VK_VIDEO_ENCODE_CONTENT_RENDERED_BIT_KHR;
            } else {
                LOG_ERROR("Invalid encodeContent: %s\n", encodeContentStr.c_str());
                return -1;
            }
        } else if (args[i] == "--tuningMode") {
            if (++i >= argc) {
                LOG_ERROR("Invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            if (!TuningModeFromName(args[i], tuningMode)) {
                LOG_ERROR("Invalid tuningMode: %s\n", args[i].c_str());
                return -1;
            }
        } else if (args[i] == "--downsampledReferenceSource") {
            if (++i >= argc) {
                LOG_ERROR("invalid parameter for %s\n", args[i-1].c_str());
                return -1;
            }
            if ((args[i] == "implementation") || (args[i] == "reconstruction")) {
                downsampledReferenceSourceRequest = VK_VIDEO_ENCODE_DOWNSAMPLED_REFERENCE_SOURCE_IMPLEMENTATION_BIT_NV;
            } else if (args[i] == "none") {
                downsampledReferenceSourceRequest = VK_VIDEO_ENCODE_DOWNSAMPLED_REFERENCE_SOURCE_NONE_NV;
            } else {
                LOG_ERROR("Invalid parameter for %s: expected implementation or none\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--downsampledPictures") {
            if ((++i >= argc) || !parseInt(args[i], downsampledPictures) ||
                (downsampledPictures < -1) || (downsampledPictures > 1)) {
                LOG_ERROR("Invalid parameter for %s: expected -1, 0 or 1\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--rateControlMode") {
            if (++i >= argc) {
                LOG_ERROR("invalid parameter for %s\n", args[i-1].c_str());
                return -1;
            }
            std::string rc = args[i];
            if ( rc == "0" || rc == "default") {
                rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DEFAULT_KHR;
            } else if (rc == "1" || rc == "disabled") {
                rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR;
            } else if (rc == "2" || rc == "cbr") {
                rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR;
            } else if (rc == "4" || rc == "vbr") {
                rateControlMode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
            } else {
                // Invalid rateControlMode
                LOG_ERROR("Invalid rateControlMode: %s\n", rc.c_str());
                return -1;
            }
        }
        else if (args[i] == "--averageBitrate") {
            if (++i >= argc || !parseUint(args[i], averageBitrate)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--maxBitrate") {
                if (++i >= argc || !parseUint(args[i], maxBitrate)) {
                    LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                    return -1;
                }
        } else if (args[i] == "--vbvBufferSize") {
            if (++i >= argc || !parseUint(args[i], vbvBufferSize)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--qpI") {
                if (++i >= argc || !parseUint(args[i], constQp.qpIntra)) {
                    LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                    return -1;
                }
        } else if (args[i] == "--qpP") {
                if (++i >= argc || !parseUint(args[i], constQp.qpInterP)) {
                    LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                    return -1;
                }
        } else if (args[i] == "--qpB") {
                if (++i >= argc || !parseUint(args[i], constQp.qpInterB)) {
                    LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                    return -1;
                }
        } else if (args[i] == "--disableEncodeParameterOptimizations") {
            disableEncodeParameterOptimizations = true;
        } else if (args[i] == "--drmFormatModifierIndex") {
            int32_t idx = -1;
            if ((++i >= argc) || !parseUint(args[i], idx)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            drmFormatModifierIndex = idx;
        } else if (args[i] == "--deviceID") {
            uint32_t deviceIdVal = 0;
            if ((++i >= argc) || !parseHex(args[i], deviceIdVal)) {
                 LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                 return -1;
             }
            deviceId = static_cast<int32_t>(deviceIdVal);
        } else if (args[i] == "--deviceUuid") {
            if (++i >= argc) {
               LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
               return -1;
            }
            size_t size = deviceUUID.StringToUUID(args[i].c_str());
            if (size != VK_UUID_SIZE) {
                LOG_ERROR("Invalid deviceUuid format used: %s with size: %zu."
                               "deviceUuid must be represented by 16 hex (32 bytes) values.", args[i].c_str(), args[i].length());
                return -1;
            }
        } else if (args[i] == "--qpMap") {
            if (++i >= argc) {
                LOG_ERROR("Invalid paramter for %s\n", args[i - 1].c_str());
                return -1;
            }
            if (args[i] == "deltaQpMap") {
                qpMapMode = DELTA_QP_MAP;
            } else if (args[i] == "emphasisMap") {
                qpMapMode = EMPHASIS_MAP;
            } else {
                LOG_ERROR("Invalid quntization map mode %s\n", args[i].c_str());
                return -1;
            }
            enableQpMap = true;
        } else if (args[i] == "--qpMapRateLimited") {
            if ((++i >= argc) || !parseInt(args[i], qpMapRateLimited) ||
                (qpMapRateLimited < -1) || (qpMapRateLimited > 1)) {
                LOG_ERROR("invalid parameter for %s (-1, 0 or 1)\n", args[i - 1].c_str());
                return -1;
            }
        } else if (args[i] == "--qpMapFileName") {
            if (++i >= argc) {
                LOG_ERROR("Invaid paramter for %s\n", args[i - 1].c_str());
                return -1;
            }
            size_t fileSize = qpMapFileHandler.SetFileName(args[i].c_str());
            if (fileSize <= 0) {
                return (int)fileSize;
            }
            enableQpMap = true;
        } else if (args[i] == "--enableHwLoadBalancing") {
            // Enables HW load balancing using multiple encoders devices when available
            enableHwLoadBalancing = true;
        } else if (args[i] == "--syncAssembly") {
            asyncAssembly = false;
        } else if (args[i] == "--assemblyThreads") {
            if (++i >= argc) {
                LOG_ERROR("Invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            uint32_t val = 0;
            if (!parseUint(args[i], val) || val == 0 || val > 16) {
                LOG_ERROR("Invalid value for --assemblyThreads (1..16)\n");
                return -1;
            }
            assemblyThreadCount = val;
        } else if (args[i] == "--testOutOfOrderRecording") {
            // Testing only - don't use this feature for production!
            LOG_WARN("%s should only be used for testing!\n", args[i].c_str());
            enableOutOfOrderRecording = true;
        } else if (args[i] == "--stopEncodeOnDisplayClose") {
            stopEncodeOnDisplayClose = true;
        } else if (args[i] == "--enableDebugEncoderInputDisplay") {
            LOG_WARN("%s Enabling the display for testing encoder input frames!\n", args[i].c_str());
            enableFramePresent = true;
        } else if (args[i] == "--intraRefreshCycleDuration") {
            if (++i >= argc || !parseUint(args[i], intraRefreshCycleDuration)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            gopStructure.SetIntraRefreshCycleDuration(intraRefreshCycleDuration);
            if (verbose) {
                LOG_INFO("Selected intraRefreshCycleDuration: %d\n", intraRefreshCycleDuration);
            }
        } else if (args[i] == "--intraRefreshMode") {
            if (++i >= argc) {
                LOG_ERROR("Invalid paramter for %s\n", args[i - 1].c_str());
                return -1;
            }

            if (args[i] == "picpartition") {
                intraRefreshMode = REFRESH_PER_PARTITION;
            } else if (args[i] == "blockrows") {
                intraRefreshMode = REFRESH_BLOCK_ROWS;
            } else if (args[i] == "blockcolumns") {
                intraRefreshMode = REFRESH_BLOCK_COLUMNS;
            } else if (args[i] == "blocks") {
                intraRefreshMode = REFRESH_BLOCKS;
            } else {
                LOG_ERROR("Invalid intra-refresh mode %s\n", args[i].c_str());
                return -1;
            }
        } else if (args[i] == "--linearEncodeInput") {
            linearEncodeInput = 1;
        } else if (args[i] == "--testIntraRefreshMidway") {
            // Testing only - don't use this feature for production!
            LOG_WARN("%s should only be used for testing!\n", args[i].c_str());
            if (++i >= argc || !parseUint(args[i], intraRefreshCycleRestartIndex)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            gopStructure.SetIntraRefreshCycleRestartIndex(intraRefreshCycleRestartIndex);
        } else if (args[i] == "--testSkipIntraRefreshStart") {
            // Testing only - don't use this feature for production!
            LOG_WARN("%s should only be used for testing!\n", args[i].c_str());
            if (++i >= argc || !parseUint(args[i], intraRefreshSkippedStartIndex)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            gopStructure.SetIntraRefreshSkippedStartIndex(intraRefreshSkippedStartIndex);
        } else if ((args[i] == "--spatialAQStrength") || (args[i] == "--temporalAQStrength") ||
                   (args[i] == "--aqDumpDir")) {
#ifndef NV_AQ_GPU_LIB_SUPPORTED
            LOG_ERROR(kAqNotBuiltErrorFormat, args[i].c_str());
            return -1;
#else // !NV_AQ_GPU_LIB_SUPPORTED
            if (++i >= argc) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            if (args[i - 1] == "--aqDumpDir") {
                aqDumpDir = args[i];
                continue;
            }
            const bool spatial = (args[i - 1] == "--spatialAQStrength");
            float& strength = spatial ? spatialAQStrength : temporalAQStrength;
            if (!parseFloat(args[i], strength)) {
                LOG_ERROR("invalid parameter for %s\n", args[i - 1].c_str());
                return -1;
            }
            // Valid range is [-1.0, 1.0], but values < -1.0 mean disabled
            if (strength > 1.0f) {
                LOG_ERROR("%s must be <= 1.0 (use < -1.0 to disable)\n",
                               spatial ? "spatialAQStrength" : "temporalAQStrength");
                return -1;
            }
#endif // !NV_AQ_GPU_LIB_SUPPORTED
        } else if (args[i] == "--psnr") {
            enablePsnrMetrics = 1;
        } else if (args[i] == "--gpuEncodeTiming") {
            gpuEncodeTiming = 1;
        } else if (args[i] == "--crcInit") {
            if (++i >= argc) {
                LOG_ERROR("--crcInit requires a comma-separated list of uint32 values\n");
                return -1;
            }
            if (!parseCommaSeparatedUint32s(args[i], crcInitValue)) {
                LOG_ERROR("Invalid --crcInit value (use comma-separated decimal or 0x hex uint32s): %s\n",
                        args[i].c_str());
                return -1;
            }
        } else if (args[i] == "--verbose") {
            verbose = true;
        } else if (args[i] == "--noDeviceFallback") {
            noDeviceFallback = true;
        } else {
            argcount++;
            arglist.push_back(args[i].c_str());
        }
    }

    // The maps of the NVIDIA AQ map library follow the final strengths: a strength in
    // [-1.0, 1.0] enables them, and a later option may disable a strength set earlier. They are
    // delta maps from the library, so they exclude an emphasis map and a map file in either
    // order of the options.
    enableAQ = ((spatialAQStrength >= -1.0f) || (temporalAQStrength >= -1.0f)) ? VK_TRUE : VK_FALSE;
    if (enableAQ) {
        if (!IsPreprocessComputeFilterEnabled()) {
            LOG_ERROR("%s", kAqNoComputeFilterError);
            return -1;
        }
        if (enableQpMap && (qpMapMode == EMPHASIS_MAP)) {
            LOG_ERROR("%s", kAqEmphasisMapError);
            return -1;
        }
        if (qpMapFileHandler.HasFileName()) {
            LOG_ERROR("%s", kAqMapFileError);
            return -1;
        }
        enableQpMap = true;
        qpMapMode = DELTA_QP_MAP;
    }

    {
        // Derived defaults + validation, shared with the direct-binding path.
        const int finalizeResult = FinalizeConfig();
        if (finalizeResult != 0) {
            return finalizeResult;
        }
    }

    return DoParseArguments(argcount, arglist.data());
}

int EncoderConfig::FinalizeConfig(const EncoderConfig::DeviceCapabilities* deviceCaps)
{
    // Extracted ParseArguments tail: runs identically after argv parsing and
    // after direct field binding (CreateCodecConfigDirect path).
    uint32_t frameCount = 0;

    // External frame input mode (IPC/service): no -i file, width/height come from caller.
    // The encoder library's InitializeExt path sets a large finite numFrames
    // (see the ext streaming config) and provides frames via
    // SetExternalInputFrame/SubmitExternalFrame -- there is no UINT32_MAX
    // sentinel on this path.
    if (!inputFileHandler.HasFileName()) {
        if (input.width == 0 || input.height == 0) {
            LOG_ERROR("An input file (-i) or --inputWidth/--inputHeight must be specified\n");
            return -1;
        }
        // External frame mode: skip file handler setup, use provided dimensions
        inputFileHandler.SetFrameGeometry(input.width, input.height, input.bpp, input.chromaSubsampling);
        // frameCount stays at the value from --numFrames (or default)
    } else {
        if (input.width == 0) {
            LOG_ERROR("The input width must be specified\n");
            return -1;
        }

        if (input.height == 0) {
            LOG_ERROR("The input height must specified\n");
            return -1;
        }

        inputFileHandler.SetFrameGeometry(input.width, input.height, input.bpp, input.chromaSubsampling);

        frameCount = inputFileHandler.GetMaxFrameCount();
    }

    if (startFrame > 0) {
        if (startFrame >= frameCount) {
            LOG_S_INFO << "startFrame " << startFrame
                      <<  " must be inferior to input file max frame count of "
                      << frameCount << ". Reseting startFrame to 0." << std::endl;
            startFrame = 0;
        } else {
            inputFileHandler.ResetFrameOffset(startFrame);
        }
    }

    if (inputFileHandler.HasFileName()) {
        // File-based input: clamp numFrames to actual file frame count
        if ((repeatInputFrames == false) &&
                ((numFrames == 0) || (numFrames > (frameCount - startFrame)))) {
            LOG_S_INFO << "numFrames " << numFrames
                      <<  " should be different from zero and inferior to input file max frame count of "
                      << frameCount << ". Using input file frame count." << std::endl;
            numFrames = frameCount;
            if (numFrames == 0) {
                LOG_ERROR("No frames found in the input file, frame count is zero. Exit.");
                return -1;
            }
        }
    }
    // External frame input: numFrames comes from the --numFrames arg; the ext
    // streaming path passes a large finite count rather than a sentinel.

    // No default output file in capture mode. SetFileName() fopen()s
    // immediately, so the guard belongs here, during parsing, rather than
    // after CreateCodecConfig returns: otherwise a host that writes no file
    // still gets a 0-byte out.264/.265/.ivf in its working directory, which
    // a process confined to a sandbox may not be permitted to create at all.
    if (!disableFileOutput && !outputFileHandler.HasFileName()) {
        const char* defaultOutName = (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) ? "out.264" :
                                     (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) ? "out.265" : "out.ivf";
        if (verbose) {
            LOG_INFO("No output file name provided. Using %s.\n", defaultOutName);
        }
        size_t fileSize = outputFileHandler.SetFileName(defaultOutName);
        if (fileSize <= 0) {
            return (int)fileSize;
        }
    }

    if ((encodeWidth == 0) || (encodeWidth > input.width)) {
        encodeWidth = input.width;
    }

    if ((encodeHeight == 0) || (encodeHeight > input.height)) {
        encodeHeight = input.height;
    }

    if ((encodeMaxWidth != 0) && (encodeWidth > encodeMaxWidth)) {
        encodeWidth = encodeMaxWidth;
    }

    if ((encodeMaxHeight != 0) && (encodeHeight > encodeMaxHeight)) {
        encodeHeight = encodeMaxHeight;
    }

    if (encodeMaxWidth == 0) {
        encodeMaxWidth = encodeWidth;
    }

    if (encodeAlignedWidth == 0) {
        encodeAlignedWidth = encodeWidth;
    }

    if (encodeMaxHeight == 0) {
        encodeMaxHeight = encodeHeight;
    }

    if (encodeAlignedHeight == 0) {
        encodeAlignedHeight = encodeHeight;
    }

    if (minQp == -1) {
        if (verbose) {
            LOG_INFO("No QP was provided. Using default value: 20.\n");
        }
        minQp = 20;
        // NOT PUSHED INTO RATE CONTROL, and deliberately so. Every consumer of
        // this field reads it only under minQpSet -- which stays clear on this
        // path, because nobody asked for a QP -- so an unset minQp reaches the
        // driver as "no clamp" rather than as 20. Validating or clamping the
        // value here against the device would therefore decide nothing: the
        // number is a documented default, not a request. A caller that wants a
        // QP clamp sets one, and the codec configs check THAT against the
        // device window and refuse it rather than narrowing it silently.
    }

    // Carried, not consumed: nothing in the tree reads codecBlockAlignment. It
    // holds the H.264 macroblock size for every codec, which is wrong for H.265
    // CTBs and AV1 superblocks, so a reader would have to derive it from the
    // device's VkVideoCapabilitiesKHR::pictureAccessGranularity rather than trust
    // this. Left as it stands rather than given a per-codec value that nothing
    // would check.
    codecBlockAlignment = H264MbSizeAlignment;

    if (enableQpMap && !qpMapFileHandler.HasFileName() && !enableAQ) {
        LOG_ERROR("No qpMap file was provided.");
        return -1;
    }

    if ((intraRefreshMode == REFRESH_NONE && intraRefreshCycleDuration > 0) ||
        (intraRefreshMode != REFRESH_NONE && intraRefreshCycleDuration == 0)) {

        LOG_ERROR("Both --intraRefreshMode and --intraRefreshCycleDuration must be "
                        "specified to enable intra-refresh.\n");
        return -1;
    }

    enableIntraRefresh = (intraRefreshMode != REFRESH_NONE) && (intraRefreshCycleDuration > 0);

    // Intra refresh is a device FEATURE, not a command-line one. Asking for it on
    // a device that does not expose it is refused here, where the request is
    // still attributable, rather than inside session creation. Without a device
    // to ask, the request stands and the session decides.
    if (enableIntraRefresh && (deviceCaps != nullptr) && !deviceCaps->intraRefreshSupported) {
        LOG_ERROR("Intra refresh was requested, but this device does not expose "
                "VkPhysicalDeviceVideoEncodeIntraRefreshFeaturesKHR::videoEncodeIntraRefresh.\n");
        return -1;
    }

    if (!enableIntraRefresh && intraRefreshCycleRestartIndex > 0) {
        LOG_ERROR("Intra-refresh must be enabled when using --testIntraRefreshMidway\n");
        return -1;
    }

    if (enableIntraRefresh && intraRefreshCycleRestartIndex >= intraRefreshCycleDuration) {
        LOG_ERROR("The value specified for --testIntraRefreshMidway must be in "
                        "the range [0, intraRefreshCycleDuration-1]\n");
        return -1;
    }

    if (!enableIntraRefresh && intraRefreshSkippedStartIndex > 0) {
        LOG_ERROR("Intra-refresh must be enabled when using --testSkipIntraRefreshStart\n");
        return -1;
    }

    if (enableIntraRefresh && intraRefreshSkippedStartIndex >= intraRefreshCycleDuration) {
        LOG_ERROR("The value specified for --testSkipIntraRefreshStart must be in "
                        "the range [0, intraRefreshCycleDuration-1]\n");
        return -1;
    }

    if (intraRefreshCycleRestartIndex > 0 && intraRefreshSkippedStartIndex > 0) {
        LOG_ERROR("Combining --testIntraRefreshMidway with --testSkipIntraRefreshStart "
                        "is not supported\n");
        return -1;
    }

    return 0;
}

VkResult EncoderConfig::CreateCodecConfigDirect(
    VkVideoCodecOperationFlagBitsKHR codecOperation,
    VkSharedBaseObj<EncoderConfig>& encoderConfig)
{
    switch ((uint32_t)codecOperation) {
        case VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR: {
            VkSharedBaseObj<EncoderConfigH264> config(new EncoderConfigH264());
            encoderConfig = config;
        } break;
        case VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR: {
            VkSharedBaseObj<EncoderConfigH265> config(new EncoderConfigH265());
            encoderConfig = config;
        } break;
        case VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR: {
            VkSharedBaseObj<EncoderConfigAV1> config(new EncoderConfigAV1());
            encoderConfig = config;
        } break;
        default:
            LOG_ERROR("[EncoderConfig] CreateCodecConfigDirect: unsupported codec 0x%x\n",
                    (unsigned)codecOperation);
            return VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR;
    }
    encoderConfig->codec = codecOperation;
    return VK_SUCCESS;
}

VkResult EncoderConfig::CreateCodecConfig(int argc, const char *argv[],
                                          VkSharedBaseObj<EncoderConfig>& encoderConfig)
{

    VkVideoCodecOperationFlagBitsKHR codec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    std::vector<std::string> args(argv, argv + argc);

    for (int32_t i = 1; i < argc; i++) {

        if (args[i] == "--codec" || args[i] == "-c") {
            std::string codecStr = args[i + 1];
            if (codecStr == "avc" || codecStr == "h264") {
                codec = VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
            } else if (codecStr == "hevc" || codecStr == "h265") {
                codec = VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
            } else if (codecStr == "av1") {
                codec = VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
            } else {
                // Invalid codec
                LOG_ERROR("Invalid codec: %s\n", codecStr.c_str());
                LOG_ERROR("Supported codecs are: avc, hevc and av1\n");
                return VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR;
            }
        } else if (args[i] == "--help" || args[i] == "-h") {
            printHelp(codec);
            return VK_ERROR_INITIALIZATION_FAILED;
        }
    }

    // Without --codec, the codec of the --encoderConfig files, which ParseArguments loads in
    // order: the last one that names a codec.
    if (codec == VK_VIDEO_CODEC_OPERATION_NONE_KHR) {
        for (int32_t i = 1; i + 1 < argc; i++) {
            if (args[i] == "--encoderConfig") {
                VkVideoCodecOperationFlagBitsKHR fileCodec = VK_VIDEO_CODEC_OPERATION_NONE_KHR;
                if (ReadCodecFromJsonFile(args[i + 1].c_str(), fileCodec) != 0) {
                    return VK_ERROR_INITIALIZATION_FAILED;
                }
                if (fileCodec != VK_VIDEO_CODEC_OPERATION_NONE_KHR) {
                    codec = fileCodec;
                }
                i++;
            }
        }
    }

    if (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {

        VkSharedBaseObj<EncoderConfigH264> vkEncoderConfigh264(new EncoderConfigH264());
        int ret = vkEncoderConfigh264->ParseArguments(argc, argv);
        if (ret != 0) {
            std::string argDump;
            for (int a = 0; a < argc; a++) {
                argDump += " ";
                argDump += argv[a];
            }
            LOG_ERROR("[EncoderConfig] H264 ParseArguments failed (ret=%d). argc=%d. Args:%s\n", ret, argc, argDump.c_str());
            fflush(stderr);
            // Don't assert — return error so caller can handle gracefully
            return VK_ERROR_INITIALIZATION_FAILED;
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        VkResult result = vkEncoderConfigh264->InitializeParameters();
        if (result != VK_SUCCESS) {
            assert(!"InitializeParameters failed");
            return result;
        }

        encoderConfig = vkEncoderConfigh264;
        return VK_SUCCESS;

    } else if (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {

        VkSharedBaseObj<EncoderConfigH265> vkEncoderConfigh265(new EncoderConfigH265());
        int ret = vkEncoderConfigh265->ParseArguments(argc, argv);
        if (ret != 0) {
            // ParseArguments has printed the reason; an invalid command line is the user's
            // input, not an internal error.
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        VkResult result = vkEncoderConfigh265->InitializeParameters();
        if (result != VK_SUCCESS) {
            assert(!"InitializeParameters failed");
            return result;
        }

        if (getenv("VKENC_DEBUG_PSNR")) {
            vkEncoderConfigh265->enablePsnrMetrics = 1;
        }
        encoderConfig = vkEncoderConfigh265;
        return VK_SUCCESS;

    } else if (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {

        VkSharedBaseObj<EncoderConfigAV1> vkEncoderConfigAV1(new EncoderConfigAV1());
        int ret = vkEncoderConfigAV1->ParseArguments(argc, argv);
        if (ret != 0) {
            // ParseArguments has printed the reason; an invalid command line is the user's
            // input, not an internal error.
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        VkResult result = vkEncoderConfigAV1->InitializeParameters();
        if (result != VK_SUCCESS) {
            assert(!"InitializeParameters failed");
            return result;
        }

        encoderConfig = vkEncoderConfigAV1;
        return VK_SUCCESS;

    } else {
        LOG_ERROR("Codec type is not selected\n. Please select it with --codec <avc or hevc or av1>, or the codec key of an --encoderConfig file\n");
        printHelp(codec);
        return VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR;
    }

    return VK_ERROR_INITIALIZATION_FAILED;
}

void EncoderConfig::InitVideoProfile()
{
    // THE ENCODE BIT DEPTHS ARE ALREADY SET, and deriving them here was the
    // defect. This function runs at session creation; InitProfileLevel() runs
    // from InitializeParameters(), well before it, and reads the same two
    // fields through EncoderConfigH265::GetCpbVclFactor(). Defaulting them
    // here meant that read saw zero. They are derived from the input in
    // InitializeParameters() now, beside encodeChromaSubsampling, which is the
    // only ordering under which every reader sees the same value.

    // Get the codec-specific profile (already set by InitProfileLevel)
    uint32_t codecProfile = GetCodecProfile();

    VkVideoEncodeUsageInfoKHR encodeUsageInfo = {};
    encodeUsageInfo.sType = VK_STRUCTURE_TYPE_VIDEO_ENCODE_USAGE_INFO_KHR;
    encodeUsageInfo.pNext = NULL;
    encodeUsageInfo.videoUsageHints = encodeUsageHints;
    encodeUsageInfo.videoContentHints = encodeContentHints;
    encodeUsageInfo.tuningMode = tuningMode;

    if (verbose) LOG_INFO("[EncoderConfig] VkVideoEncodeUsageInfoKHR:\n"
            "  videoUsageHints   = 0x%x%s\n"
            "  videoContentHints = 0x%x\n"
            "  tuningMode        = %d (%s)\n",
            encodeUsageHints,
            (encodeUsageHints & VK_VIDEO_ENCODE_USAGE_STREAMING_BIT_KHR) ? " (STREAMING)" : "",
            encodeContentHints,
            tuningMode,
            (tuningMode == VK_VIDEO_ENCODE_TUNING_MODE_DEFAULT_KHR)            ? "DEFAULT" :
            (tuningMode == VK_VIDEO_ENCODE_TUNING_MODE_HIGH_QUALITY_KHR)       ? "HIGH_QUALITY" :
            (tuningMode == VK_VIDEO_ENCODE_TUNING_MODE_LOW_LATENCY_KHR)        ? "LOW_LATENCY" :
            (tuningMode == VK_VIDEO_ENCODE_TUNING_MODE_ULTRA_LOW_LATENCY_KHR)  ? "ULTRA_LOW_LATENCY" :
            (tuningMode == VK_VIDEO_ENCODE_TUNING_MODE_LOSSLESS_KHR)           ? "LOSSLESS" : "UNKNOWN");

    // Create video profile with the codec-specific profile
    videoCoreProfile = VkVideoCoreProfile(codec, encodeChromaSubsampling,
                                          GetComponentBitDepthFlagBits(encodeBitDepthLuma),
                                          GetComponentBitDepthFlagBits(encodeBitDepthChroma),
                                          codecProfile,
                                          VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR, // interlaced video is not supported with encode
                                          encodeUsageInfo);
}

bool EncoderConfig::InitRateControl()
{
    uint32_t levelBitRate = ((rateControlMode != VK_VIDEO_ENCODE_RATE_CONTROL_MODE_DISABLED_BIT_KHR) && hrdBitrate == 0)
                                ? averageBitrate
                                :            // constrained by avg bitrate
                                hrdBitrate;  // constrained by max bitrate

    // If no bitrate is specified, use the level limit
    if (averageBitrate == 0) {
        averageBitrate = hrdBitrate ? hrdBitrate : levelBitRate;
    }

    // If no HRD bitrate is specified, use 3x average for VBR (without going above level limit) or equal to average bitrate for
    // CBR
    if (hrdBitrate == 0) {
        if ((rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR) && (averageBitrate < levelBitRate)) {
            hrdBitrate = std::min(averageBitrate * 3, levelBitRate);
        } else {
            hrdBitrate = averageBitrate;
        }
    }

    // avg bitrate must not be higher than max bitrate,
    if (averageBitrate > hrdBitrate) {
        averageBitrate = hrdBitrate;
    }

    if (rateControlMode == VK_VIDEO_ENCODE_RATE_CONTROL_MODE_CBR_BIT_KHR) {
        hrdBitrate = averageBitrate;
    }

    return true;
}


// ===========================================================================
// Colour contract for the RGBA->YCbCr preprocess filter.  ==  CC-1  ==
// ===========================================================================
//
// A table-shaped test walks every code point
// (test/encoder-ext-filter, CaseMatrixDispositionTable), so a change to a
// disposition shows up as a test diff in a review rather than as a behaviour
// difference on a GPU.
//
// THE RULE, in one sentence: an unnamed matrix is a DESCRIPTION, not a
// request -- derive it, apply it, and signal the matrix actually applied; a
// NAMED matrix we cannot apply is refused.
//
//   H.273  name                 disposition on the FILTER lane   signalled
//   -----  -------------------  ------------------------------   ---------
//   absent no colour descr.     BT.709 model, write nothing      nothing
//   0      Identity / GBR       UNNAMED (see note)               derived
//   1      BT.709               honour                           1
//   2      Unspecified          UNNAMED -> derive from primaries derived
//   3      reserved             refuse                           --
//   4      FCC                  refuse                           --
//   5      BT.470BG             honour (YCBCR_601)               5
//   6      SMPTE 170M           honour (YCBCR_601)               6
//   7      SMPTE 240M           refuse                           --
//   8      YCoCg                refuse                           --
//   9      BT.2020 NCL          honour (YCBCR_2020)              9
//   10     BT.2020 CL           honour, approximated as NCL      10
//   11     SMPTE 2085           refuse                           --
//   12-14  chroma-derived/ICtCp refuse                           --
//   255    unknown / INVALID    refuse                           --
//
// NOTE ON 0. H.273 matrix 0 (identity, GBR) is a real code point: an RGB
// producer carries it. On this library's ext surface 0 is definitionally
// "not supplied" and is rewritten to 2 before it reaches anything
// (vulkan_video_encoder_ext.cpp, grep `0 IS "NOT SUPPLIED" ON THIS SURFACE`).
// So the `case 0` arm below cannot be reached by any producer in this tree,
// and code point 0 arriving on the public field behaves as UNNAMED -- which
// is the same disposition the table gives it. The arm stays as defence for a
// producer that can name 0, so the rule has no hole.
//
// THE DIRECT LANE (NV12 / P010 / I420) IS NOT SUBJECT TO ANY OF THIS. The
// caller's Y'CbCr passes through untouched, the VUI describes the caller's own
// data, and the matrix is the caller's business -- see
// CaseYcbcrSessionKeepsAMatrixTheFilterCannotProduce.

// The derivation for an UNNAMED matrix, from the declared primaries:
//
//     primaries 6 (SMPTE 170M)  -> matrix 6 (SMPTE 170M)
//     primaries 9 (BT.2020)     -> matrix 9 (BT.2020 NCL)
//     everything else           -> matrix 1 (BT.709)
//
// with two further rows:
//
//   * primaries 5 (BT.470BG) also derives 6. 5 and 6 are the 625-line and
//     525-line spellings of the same BT.601 family and share one matrix
//     (this file's own `case 5: case 6:` arm maps both to YCBCR_601), so
//     sending 5 to BT.709 would be the one arm of the family that disagrees
//     with the other.
//   * primaries 7 (SMPTE 240M) also derives 6. The 240M and 170M PRIMARIES
//     are the same chromaticities; only the transfer differs. Deriving 6 is
//     truthful because 6 is the matrix the filter will actually build --
//     matrix 7 is REFUSED by this contract, so it is not an option to derive.
//
// H.273 PRIMARIES CODE POINT 10 IS DELIBERATELY NOT IN THE BT.2020 ARM. It is
// SMPTE ST 428-1 (CIE 1931 XYZ), not BT.2020. Only MATRIX 10 is BT.2020
// (constant luminance). Anything with XYZ primaries and no named matrix falls
// to BT.709 with the rest of the "we were not told" set.
//
// PRIMARIES AND TRANSFER ARE NOT TOUCHED by the caller of this: the filter
// performs no primaries conversion and applies no transfer function
// ("This filter applies the colour MATRIX ONLY", VulkanFilterYuvCompute.cpp).
// RANGE IS NOT TOUCHED EITHER, and this does NOT diverge from the D3D12
// precedent, which preserves it: the caller's video_full_range_flag is carried
// through to the filter unchanged. VkVideoEncoder.cpp turns it into the
// conversion's ycbcrRange (ITU_FULL when set, ITU_NARROW when clear);
// VulkanFilterYuvCompute::InitRGBA2YCBCR reads that field back out as
// isLimitedRange and passes it to GenRgbToYCbCrConversion, which folds the
// narrow-range scale and offset into the conversion ONLY when narrow was asked
// for and emits nothing for full range. The filter can therefore be asked for
// full range, and what it emits is what the VUI advertises. Range is simply
// not this function's business: the derivation decides the MATRIX and nothing
// else.
uint8_t EncoderConfig::DeriveMatrixFromPrimaries(uint8_t primaries)
{
    switch (primaries) {
    case 9:   // BT.2020
        return 9;
    case 5:   // BT.470BG      -- extension, see above
    case 6:   // SMPTE 170M    -- the precedent's own row
    case 7:   // SMPTE 240M    -- extension, see above
        return 6;
    default:
        return 1;
    }
}

bool EncoderConfig::ResolveRgbToYcbcrMatrix(
    VkSamplerYcbcrModelConversion* outModel)
{
    // WHY A SWITCH WITH A DEFAULT ARM IS THE WRONG SHAPE HERE. Such an arm logs
    // that the caller "names no matrix the RGBA->YCbCr filter can express;
    // converting as BT.709", substitutes BT.709 FOR THE FILTER ONLY, leaves
    // matrix_coefficients untouched and returns success. A caller declaring 2
    // (Unspecified) or 7 (SMPTE 240M) then gets BT.709 pixels under a non-BT.709
    // label, on the SUCCESS path, with nothing between it and a conforming
    // decoder mis-colouring the result but a line on stderr. "Warn and diverge"
    // is not a contract.
    //
    // Every arm below either makes the label TRUE or REFUSES.
    //
    //   NOT DECLARED (color_description_present_flag == 0)
    //     Nothing is advertised, so nothing can disagree. Convert as BT.709,
    //     which is the practical default for HD content and therefore the
    //     matrix an undeclared input is overwhelmingly likely to want.
    //
    //     NOT because a decoder infers it. The SPEC inference for an absent
    //     colour description is 2, Unspecified -- H.264 E.2.1 and H.265 E.3.1
    //     say so, and AV1's colour config left undeclared means the same --
    //     so "what an H.26x decoder assumes" was a de facto convention
    //     described as a normative rule. The CHOICE is unchanged and is
    //     right; only its justification was wrong.
    //     matrix_coefficients is deliberately NOT written: raising it without
    //     the presence flag would put a value in the config that no bitstream
    //     ever carries, and the ext probe would then report a colour the
    //     stream does not have.
    //
    //   1, 5, 6, 9, 10  EXPRESSIBLE. Use it; the label is already true.
    //     (5 and 6 are the same matrix; 9 and 10 both map to the BT.2020
    //     model this filter has -- see the note on 10 below.)
    //
    //   2 (Unspecified), declared
    //     DERIVE the matrix from the declared PRIMARIES, apply it, and
    //     signal what was applied. The caller declined to NAME a matrix, so
    //     there is no request here to ignore -- but there IS information, and
    //     this arm used to throw it away by coercing to BT.709 unconditionally.
    //     A caller supplying colourPrimaries 9 and transferCharacteristics 16
    //     -- exactly what an HDR caller supplies, and the case this arm was
    //     written for -- got BT.709 chroma under BT.2020 primaries. Now it
    //     gets a consistent BT.2020 NCL declaration and BT.2020 pixels.
    //     See DeriveMatrixFromPrimaries for the mapping, which rows come from
    //     the D3D12 precedent and which two are extensions.
    //
    //   0 (Identity/GBR)
    //     REFUSE, and UNREACHABLE THROUGH EVERY PRODUCER IN THIS TREE. 0
    //     asserts the samples ARE RGB, which is the one thing a filter whose
    //     entire job is to make them not-RGB cannot deliver -- so the refusal
    //     is right. It is also defence rather than enforcement: the ext
    //     binder maps a 0 on its public field to "not supplied" and writes 2,
    //     and EncoderConfigJsonLoader.cpp never raises
    //     color_description_present_flag at all, so nothing in this tree can
    //     present 0 WITH the presence flag up. Kept anyway; see the CC-1
    //     block above for why an unreachable arm is not deleted.
    //
    //   7 (SMPTE 240M), 3, 4, 8, 11..14 and everything else
    //     REFUSE. They name a real, DIFFERENT matrix that was asked for and
    //     cannot be produced: honouring it is impossible and overriding it is
    //     accepted-and-ignored. A contradiction rather than an omission, so
    //     it ends initialization with a reason.
    if (outModel == nullptr) {
        return false;
    }

    if (!color_description_present_flag) {
        // NOTHING WAS DECLARED ABOUT THE BITSTREAM -- but the caller may still
        // have declared its INPUT, and the input's primaries are what the
        // matrix is a function of. Deriving from them is strictly better
        // informed than the BT.709 default, and it is the same derivation the
        // declared-description arm runs.
        if (inputColourPrimaries != 0) {
            const uint8_t derived =
                DeriveMatrixFromPrimaries(inputColourPrimaries);
            *outModel = (derived == 9)
                            ? VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020
                            : (derived == 6)
                                  ? VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601
                                  : VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
            return true;
        }
        // A GENUINELY UNDECLARED INPUT still falls to BT.709, and that
        // fallback is the regression control for the arm above: a caller that
        // chains nothing gets exactly what it got before.
        *outModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
        return true;
    }

    switch (matrix_coefficients) {
    case 5:   // BT.601-7 625 (PAL/SECAM)
    case 6:   // BT.601-7 525 (NTSC) -- the same matrix
        *outModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601;
        return true;
    case 9:   // BT.2020 non-constant luminance
    case 10:  // BT.2020 constant luminance
        // 10 is ACCEPTED AND APPROXIMATED, and that is stated rather than
        // hidden: VkSamplerYcbcrModelConversion has one BT.2020 value and it
        // is the non-constant-luminance matrix. Constant luminance is a
        // different derivation, not a different set of constants, and no
        // Vulkan sampler model expresses it. It is not refused because the
        // primaries, the transfer function and the range -- everything else
        // the label carries -- are unaffected, and because the encoder that
        // consumes this has no constant-luminance path to steer a caller to.
        *outModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020;
        return true;
    case 1:   // BT.709
        *outModel = VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
        return true;
    case 0:   // Identity/GBR -- see the CC-1 block; unreachable here.
        LOG_ERROR("EncoderConfig: matrix_coefficients 0 (Identity/GBR) "
                "asserts the samples ARE R'G'B'. The RGBA->YCbCr preprocess "
                "filter exists to make them not-R'G'B', so this cannot be "
                "honoured and must not be silently overridden. NOTE: no "
                "producer in this tree can reach this arm -- the ext binder "
                "maps 0 on its public field to \"not supplied\" -- so if you "
                "are reading this, a NEW producer has appeared.\n");
        return false;
    case 2: { // Unspecified -- derive from primaries, signal what was applied.
        // THE INPUT'S PRIMARIES WHEN THEY WERE DECLARED; THE BITSTREAM'S
        // OTHERWISE. The matrix is a property of the samples being converted,
        // so the input side is the right side to read. The fallback to the
        // output field is sound only because this library implements no
        // primaries conversion, which makes the two necessarily equal; it is
        // written this way so that identity is documented rather than implicit,
        // and so the day a primaries conversion exists the wrong reading is not
        // already in place.
        const uint8_t sourcePrimaries = (inputColourPrimaries != 0)
                                            ? inputColourPrimaries
                                            : colour_primaries;
        const uint8_t derived = DeriveMatrixFromPrimaries(sourcePrimaries);
        *outModel = (derived == 9)
                        ? VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_2020
                        : (derived == 6)
                              ? VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601
                              : VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709;
        matrix_coefficients = derived;
        LOG_WARN("EncoderConfig: matrix_coefficients 2 (Unspecified) was "
                "declared with a colour description and the RGBA->YCbCr "
                "filter must pick a matrix; DERIVED %u from the %s primaries "
                "%u, converting with it and SIGNALLING it so the bitstream "
                "describes the samples it carries.\n",
                (unsigned)derived,
                (inputColourPrimaries != 0) ? "INPUT's" : "bitstream's",
                (unsigned)sourcePrimaries);
        return true;
    }
    default:
        LOG_ERROR("EncoderConfig: matrix_coefficients %u names no matrix the "
                "RGBA->YCbCr preprocess filter can produce. Refusing rather "
                "than converting as BT.709 under this label: that would put "
                "BT.709 pixels in a stream that claims otherwise. Declare 1 "
                "(BT.709), 5/6 (BT.601), 9/10 (BT.2020), or 2 (Unspecified, "
                "which is DERIVED from colour_primaries and signalled as the "
                "matrix actually applied), or submit YCbCr input that needs "
                "no colour conversion.\n",
                (unsigned)matrix_coefficients);
        return false;
    }
}

void EncoderConfig::ApplyPreprocessFilterChromaSiting()
{
    // The filter dispatches one thread per OUTPUT chroma sample and derives
    // that sample with VulkanFilterYuvCompute::GenAverageChromaBlock, a 2x2
    // box average of the block's Cb and Cr. The result therefore sits at the
    // CENTRE of the 2x2 luma block in both axes -- MPEG-1 / JPEG siting,
    // which is MIDPOINT horizontally and MIDPOINT vertically, and which is
    // exactly what xChromaOffset / yChromaOffset already default to.
    //
    // Only two of the four (x, y) combinations name an H.26x code point:
    //   MIDPOINT / MIDPOINT      -> chroma_sample_loc_type 1 (centre)
    //   COSITED_EVEN / MIDPOINT  -> chroma_sample_loc_type 0 (left, MPEG-2)
    // Anything else is left UNSIGNALLED on purpose. An unsignalled H.26x
    // stream defaults to type 0, and a wrong signal is worse than an absent
    // one: it is the same "declared colour that is not the colour written"
    // failure this whole change exists to remove.
    //
    // This encoder emits frame pictures only, never fields, so the top and
    // bottom field types describe the same sample position -- see
    // EncoderConfigH264/H265::InitVuiParameters, which write both.
    if ((xChromaOffset == VK_CHROMA_LOCATION_MIDPOINT) &&
        (yChromaOffset == VK_CHROMA_LOCATION_MIDPOINT)) {
        chroma_loc_info_present_flag = 1;
        chroma_sample_loc_type       = 1;
    } else if ((xChromaOffset == VK_CHROMA_LOCATION_COSITED_EVEN) &&
               (yChromaOffset == VK_CHROMA_LOCATION_MIDPOINT)) {
        chroma_loc_info_present_flag = 1;
        chroma_sample_loc_type       = 0;
    }
}

void EncoderConfig::ResolvePictureEdgeReplication(const VulkanDeviceContext* vkDevCtx)
{
    if (enablePictureRowColReplication != 3) {
        inputPictureRowColReplication = enablePictureRowColReplication;
        downsampledPictureRowColReplication = enablePictureRowColReplication;
    } else if (!VulkanVideoCapabilities::IsVideoEncodeDownsampledPicturesSupported(vkDevCtx)) {
        // No report of how the implementation reads the padding: replicate, as the core
        // encodeInputPictureGranularity rules recommend.
        inputPictureRowColReplication = 1;
        downsampledPictureRowColReplication = 1;
    } else {
        const VkVideoEncodeDownsampledPicturesCapabilityFlagsNV flags = downsampledPicturesCapabilities.flags;
        inputPictureRowColReplication =
            ((flags & VK_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_CAPABILITY_ENCODE_INPUT_MARGIN_READ_BIT_NV) != 0) ? 1 : 0;
        // The implementation produces the margin of the downsampled reference pictures it keeps;
        // only the downsampled input pictures' margin is the application's.
        downsampledPictureRowColReplication =
            ((flags & VK_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_CAPABILITY_DOWNSAMPLED_MARGIN_READ_BIT_NV) != 0) ? 1 : 0;
        // The NVIDIA AQ map library reads luma past the coded extent, up to the codec's alignment,
        // from an image the filter writes with the blocks of the input picture: they reach that
        // far only when the input picture's edges are replicated.
        if (enableAQ) {
            inputPictureRowColReplication = 1;
        }
    }
    if (verbose) {
        LOG_INFO("Picture edge replication: input %u, downsampled %u (capability flags 0x%x)\n",
                 inputPictureRowColReplication, downsampledPictureRowColReplication,
                 downsampledPicturesCapabilities.flags);
    }
}

// The encoder follows specification version 1 of VK_NV_video_encode_downsampled_pictures, whose
// definitions come from the Vulkan headers or, while those do not carry the extension, from
// vulkan_video_encode_downsampled_pictures_nv.h. Another revision can change what a structure
// means without changing its name, so headers of another version stop the build here: revisit
// the encoder and the local definitions when the extension is published.
static_assert(VK_NV_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_SPEC_VERSION == 1,
              "the encoder implements VK_NV_video_encode_downsampled_pictures specification version 1");

void EncoderConfig::ResolveRateLimitedQpMap(const VulkanDeviceContext* vkDevCtx)
{
    useRateLimitedQpMap = false;
    const bool requested = (qpMapRateLimited == 1) || ((qpMapRateLimited == -1) && enableAQ);
    if (!enableQpMap || (qpMapMode != DELTA_QP_MAP) || !requested) {
        return;
    }
    const bool featureSupported = VulkanVideoCapabilities::IsVideoEncodeRateLimitedQuantizationMapSupported(vkDevCtx);
    // A profile that reports no sign applies a rate-limited map exactly, so marking the maps
    // changes nothing there.
    const VkVideoEncodeRateLimitedQuantizationMapFlagsNV limitedSigns =
        featureSupported ? rateLimitedQuantizationMapCapabilities.rateLimitedDeltaFlags : 0;
    const bool profileSupported = (limitedSigns != 0);
    useRateLimitedQpMap = profileSupported;
    if ((qpMapRateLimited == 1) && !profileSupported) {
        LOG_ERROR("Rate-limited delta maps requested, but %s; the maps are exact\n",
                  featureSupported ? "the video profile limits no delta sign"
                                   : "VK_NV_video_encode_rate_limited_quantization_map is not available");
    }
    if (verbose) {
        const bool negative = (limitedSigns & VK_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_LIMIT_NEGATIVE_DELTAS_BIT_NV) != 0;
        const bool positive = (limitedSigns & VK_VIDEO_ENCODE_RATE_LIMITED_QUANTIZATION_MAP_LIMIT_POSITIVE_DELTAS_BIT_NV) != 0;
        LOG_INFO("Rate-limited delta maps: feature %s, profile limits %s deltas, %s\n",
                 featureSupported ? "supported" : "not supported",
                 (negative && positive) ? "negative and positive" : negative ? "negative" : positive ? "positive" : "no",
                 useRateLimitedQpMap ? "used" : "not used");
    }
}

VkResult EncoderConfig::ResolveDownsampledPictures(const VulkanDeviceContext* vkDevCtx)
{
    useDownsampledPictures = false;
    downsampledReferenceSource = VK_VIDEO_ENCODE_DOWNSAMPLED_REFERENCE_SOURCE_NONE_NV;
    if (downsampledPictures == 0) {
        return VK_SUCCESS;
    }

    const bool featureSupported = VulkanVideoCapabilities::IsVideoEncodeDownsampledPicturesSupported(vkDevCtx);
    const bool profileSupported = featureSupported &&
        ((downsampledPicturesCapabilities.flags & VK_VIDEO_ENCODE_DOWNSAMPLED_PICTURES_CAPABILITY_DOWNSAMPLED_INPUT_BIT_NV) != 0) &&
        // The input compute filter produces 2x2 pictures, so the session's factors are 2x2 alone.
        ((downsampledPicturesCapabilities.supportedDownsampleFactors & VK_VIDEO_ENCODE_DOWNSAMPLE_FACTOR_2X2_BIT_NV) != 0);
    const bool preferred = profileSupported &&
        (downsampledPicturesQualityLevelProperties.prefersDownsampledPictures == VK_TRUE);
    // Below minEncodeInputCodedExtent the implementation never reads the pictures.
    const bool aboveFloor =
        (encodeWidth  >= downsampledPicturesCapabilities.minEncodeInputCodedExtent.width) &&
        (encodeHeight >= downsampledPicturesCapabilities.minEncodeInputCodedExtent.height);

    if (verbose) {
        LOG_INFO("Downsampled pictures: feature %s, profile %s (flags 0x%x, reference sources 0x%x, "
                 "min input %u x %u), quality level %u %s them (preferred reference source 0x%x)\n",
                 featureSupported ? "supported" : "not supported",
                 profileSupported ? "supported" : "not supported",
                 downsampledPicturesCapabilities.flags,
                 downsampledPicturesCapabilities.supportedReferenceSources,
                 downsampledPicturesCapabilities.minEncodeInputCodedExtent.width,
                 downsampledPicturesCapabilities.minEncodeInputCodedExtent.height,
                 qualityLevel, preferred ? "prefers" : "does not prefer",
                 downsampledPicturesQualityLevelProperties.preferredReferenceSource);
    }

    // The NVIDIA AQ map library reads the input filter's 2x2 subsampled output as a luma image.
    // With downsampled pictures that output is the picture, and the library reads its luma plane:
    // it reads the pictures of the frames around each frame while those frames are encoded, in
    // GENERAL, the only layout its storage images allow, so the encode reads them in GENERAL as
    // well, which needs unifiedImageLayoutsVideo.
    const bool layoutsAllowAdaptiveQuantization = !AdaptiveQuantizationMayReadDownsampledPictures() ||
                                                  VulkanVideoCapabilities::IsUnifiedImageLayoutsVideoSupported(vkDevCtx);

    if (downsampledPictures == 1) {
        if (!profileSupported) {
            LOG_ERROR("Downsampled pictures requested, but %s\n",
                      featureSupported ? "the video profile does not support them"
                                       : "VK_NV_video_encode_downsampled_pictures is not available");
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        // The input compute filter is what produces the pictures.
        if (!IsPreprocessComputeFilterEnabled()) {
            LOG_ERROR("Downsampled pictures requested, but the input compute filter that "
                      "produces them is disabled\n");
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        if (!layoutsAllowAdaptiveQuantization) {
            LOG_ERROR("Downsampled pictures requested with the NVIDIA AQ map library, but the "
                      "unifiedImageLayoutsVideo feature (VK_KHR_unified_image_layouts) is not "
                      "available\n");
            return VK_ERROR_FEATURE_NOT_PRESENT;
        }
        useDownsampledPictures = true;
    } else {
        useDownsampledPictures = IsPreprocessComputeFilterEnabled() && layoutsAllowAdaptiveQuantization &&
                                 preferred && aboveFloor;
        if (verbose && IsPreprocessComputeFilterEnabled() && preferred && aboveFloor &&
            !layoutsAllowAdaptiveQuantization) {
            LOG_INFO("Downsampled pictures not used: with the NVIDIA AQ map library they need "
                     "the unifiedImageLayoutsVideo feature (VK_KHR_unified_image_layouts), "
                     "which is not available\n");
        }
    }

    // The requested source: the downsampled reference pictures the implementation keeps with the
    // DPB pictures (IMPLEMENTATION), or none. The source is the same for every encode of the
    // session, so the downsampled picture mode changes only where downsampled pictures start or
    // stop, at a closed GOP (ChainDownsampledPictures).
    if (useDownsampledPictures &&
        ((downsampledPicturesCapabilities.supportedReferenceSources & downsampledReferenceSourceRequest) != 0) &&
        (downsampledPicturesQualityLevelProperties.preferredReferenceSource !=
         VK_VIDEO_ENCODE_DOWNSAMPLED_REFERENCE_SOURCE_NONE_NV)) {
        downsampledReferenceSource = downsampledReferenceSourceRequest;
    }
    return VK_SUCCESS;
}
