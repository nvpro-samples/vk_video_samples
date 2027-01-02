/*
* Copyright 2017-2022 NVIDIA Corporation.  All rights reserved.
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

#include <cassert>
#include <iostream>
#include "VkDecoderUtils/VideoStreamDemuxer.h"
#include "Logger.h"

extern "C" {
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
#ifndef FF_API_OLD_BSF
#include <libavcodec/bsf.h>
#endif
}

inline bool check(int e, int iLine, const char *szFile) {
    if (e < 0) {
        LOG_S_ERROR << "General error " << e << " at line " << iLine << " in file " << szFile;
        return false;
    }
    return true;
}

#define ck(call) check(call, __LINE__, __FILE__)

class FFmpegDemuxer : public VideoStreamDemuxer {

public:
    class DataProvider {
    public:
        virtual ~DataProvider() {}
        virtual int GetData(uint8_t *pBuf, int nBuf) = 0;
    };

private:
    // Initialize stream and demuxer

    int Initialize(int32_t defaultWidth = 1920,
                   int32_t defaultHeight = 1080,
                   int32_t defaultBitDepth = 12)
    {

        if (!fmtc) {
            LOG_S_ERROR << "No AVFormatContext provided.";
            return -1;
        }

        LOG_S_INFO << "Media format: " << fmtc->iformat->long_name << " (" << fmtc->iformat->name << ")" << std::endl;

        ck(avformat_find_stream_info(fmtc, NULL));
        videoStream = av_find_best_stream(fmtc, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
        if (videoStream < 0) {
            LOG_S_ERROR << "FFmpeg error: " << __FILE__ << " " << __LINE__ << " " << "Could not find stream in input file";
            return -1;
        }

        //fmtc->streams[iVideoStream]->need_parsing = AVSTREAM_PARSE_NONE;
        videoCodec = fmtc->streams[videoStream]->codecpar->codec_id;
        codedWidth = fmtc->streams[videoStream]->codecpar->width;
        codedHeight = fmtc->streams[videoStream]->codecpar->height;
        format = (AVPixelFormat)fmtc->streams[videoStream]->codecpar->format;
        // Component depth comes from ffmpeg's pixel-format descriptor, not a hand-written
        // AV_PIX_FMT_* list. Such a list has to name every high-bit-depth format there
        // is -- yuv422p10le/12le, yuv444p10le/12le, p010le, gbrp12le -- and whatever it
        // misses falls through to the 8-bit initializer, which is not an error but a
        // plausible wrong number that travels on into the video profile. comp[].depth is
        // defined for every pixel format ffmpeg knows.
        codedLumaBitDepth = 8;
        codedChromaBitDepth = 8;
        const AVPixFmtDescriptor* pixDesc = av_pix_fmt_desc_get(format);
        if (pixDesc != nullptr) {
            codedLumaBitDepth = pixDesc->comp[0].depth;
            // Monochrome has no chroma plane; mirror luma so the profile stays coherent.
            codedChromaBitDepth = (pixDesc->nb_components > 1) ? pixDesc->comp[1].depth
                                                              : codedLumaBitDepth;
        }
        isStreamDemuxer = (!strcmp(fmtc->iformat->long_name, "QuickTime / MOV") ||
                 !strcmp(fmtc->iformat->long_name, "FLV (Flash Video)") ||
                 !strcmp(fmtc->iformat->long_name, "Matroska / WebM"));

        /**
         * Codec-specific bitstream restrictions that the stream conforms to.
         */
        profile = fmtc->streams[videoStream]->codecpar->profile;
        level = fmtc->streams[videoStream]->codecpar->level;

        /**
         * Video only. The aspect ratio (width / height) which a single pixel
         * should have when displayed.
         *
         * When the aspect ratio is unknown / undefined, the numerator should be
         * set to 0 (the denominator may have any value).
         */
        sample_aspect_ratio = fmtc->streams[videoStream]->codecpar->sample_aspect_ratio;

        /**
         * Video only. The order of the fields in interlaced video.
         */
        field_order = fmtc->streams[videoStream]->codecpar->field_order;

        /**
         * Video only. Additional colorspace characteristics.
         */
        colorRange = fmtc->streams[videoStream]->codecpar->color_range;
        colorPrimaries = fmtc->streams[videoStream]->codecpar->color_primaries;
        colorTransferCharacteristics = fmtc->streams[videoStream]->codecpar->color_trc;
        colorSpace = fmtc->streams[videoStream]->codecpar->color_space;
        chromaLocation = fmtc->streams[videoStream]->codecpar->chroma_location;

#if (LIBAVCODEC_VERSION_MAJOR < 58)
        pPkt = (AVPacket *)av_malloc(sizeof(AVPacket));
        av_init_packet(pPkt);
#else
        pPkt = av_packet_alloc();
#endif // (LIBAVCODEC_VERSION_MAJOR < 58)
        pPkt->data = NULL;
        pPkt->size = 0;
#if (LIBAVCODEC_VERSION_MAJOR < 58)
        pktFiltered = (AVPacket *)av_malloc(sizeof(AVPacket));
        av_init_packet(pktFiltered);
#else
        pktFiltered = av_packet_alloc();
#endif
        pktFiltered->data = NULL;
        pktFiltered->size = 0;

        if (isStreamDemuxer) {
            const AVBitStreamFilter *bsf = NULL;

            if (videoCodec == AV_CODEC_ID_H264) {
                bsf = av_bsf_get_by_name("h264_mp4toannexb");
            } else if (videoCodec == AV_CODEC_ID_HEVC) {
                bsf = av_bsf_get_by_name("hevc_mp4toannexb");
            } else if (videoCodec == AV_CODEC_ID_AV1) {
                bsf = av_bsf_get_by_name("av1_metadata");
            } else if (videoCodec == AV_CODEC_ID_VP9) {
                bsf = av_bsf_get_by_name("vp9_metadata");
            }

            if (!bsf) {
                LOG_S_ERROR << "FFmpeg error: " << __FILE__ << " " << __LINE__ << " " << "av_bsf_get_by_name(): " << videoCodec << " failed";
                return -1;
            }
            ck(av_bsf_alloc(bsf, &bsfc));
            // The filter owns its input parameters, which av_bsf_free frees: a copy of the stream's.
            ck(avcodec_parameters_copy(bsfc->par_in, fmtc->streams[videoStream]->codecpar));
            ck(av_bsf_init(bsfc));
        }

        if (fmtc->streams[videoStream]->codecpar->width == 0) {
            codedWidth = defaultWidth;
        }
        if (fmtc->streams[videoStream]->codecpar->height == 0) {
            codedHeight = defaultHeight;
        }
        if (fmtc->streams[videoStream]->codecpar->format == -1) {
            // No pixel format in the container: fall back to the caller's default for
            // both components, so the profile does not end up with mismatched depths.
            codedLumaBitDepth = defaultBitDepth;
            codedChromaBitDepth = defaultBitDepth;
        }

        return 0;
    }

    AVFormatContext *CreateFormatContext(DataProvider *pDataProvider) {

        AVFormatContext *ctx = NULL;
        if (!(ctx = avformat_alloc_context())) {
            LOG_S_ERROR << "FFmpeg error: " << __FILE__ << " " << __LINE__;
            return NULL;
        }

        uint8_t *avioc_buffer = NULL;
        int avioc_buffer_size = 8 * 1024 * 1024;
        avioc_buffer = (uint8_t *)av_malloc(avioc_buffer_size);
        if (!avioc_buffer) {
            LOG_S_ERROR << "FFmpeg error: " << __FILE__ << " " << __LINE__;
            return NULL;
        }
        avioc = avio_alloc_context(avioc_buffer, avioc_buffer_size,
            0, pDataProvider, &ReadPacket, NULL, NULL);
        if (!avioc) {
            LOG_S_ERROR << "FFmpeg error: " << __FILE__ << " " << __LINE__;
            return NULL;
        }
        ctx->pb = avioc;

        ck(avformat_open_input(&ctx, NULL, NULL, NULL));
        return ctx;
    }

    AVFormatContext *CreateFormatContext(const char *pFilePath, enum AVCodecID videoCodecId,
                                         const AVInputFormat *inputFormat) {
        avformat_network_init();

        AVFormatContext *ctx = avformat_alloc_context();
        ctx->video_codec_id = videoCodecId;
        if (videoCodecId != AV_CODEC_ID_NONE) {
            ctx->video_codec = avcodec_find_decoder(videoCodecId);
        }
        ck(avformat_open_input(&ctx, pFilePath, inputFormat, NULL));
        return ctx;
    }

    FFmpegDemuxer(const char *pFilePath,
                  enum AVCodecID video_codec_id = AV_CODEC_ID_NONE /* Forced video codec_id */,
                  const AVInputFormat *inputFormat = nullptr)
        : VideoStreamDemuxer(),
          fmtc()
        , avioc()
        , pPkt()
        , pktFiltered()
        , bsfc()
        , videoStream()
        , isStreamDemuxer()
        , videoCodec()
        , codedWidth()
        , codedHeight()
        , codedLumaBitDepth()
        , codedChromaBitDepth()
        , format()
        , profile()
        , level()
        , sample_aspect_ratio()
        , field_order()
        , colorRange()
        , colorPrimaries()
        , colorTransferCharacteristics()
        , colorSpace()
        , chromaLocation()
        {
            fmtc = CreateFormatContext(pFilePath, video_codec_id, inputFormat);
        }

    public:
    virtual ~FFmpegDemuxer() {

        if (pPkt) {
#if (LIBAVCODEC_VERSION_MAJOR < 58)
            if (pPkt->data) {
                av_packet_unref(pPkt);
            }
            av_free(pPkt);
#else // (LIBAVCODEC_VERSION_MAJOR < 58)
            av_packet_free(&pPkt);
#endif // (LIBAVCODEC_VERSION_MAJOR < 58)
            pPkt = nullptr;
        }

        if (pktFiltered) {
#if (LIBAVCODEC_VERSION_MAJOR < 58)
            if (pktFiltered->data) {
                av_packet_unref(pktFiltered);
            }
            av_free(pktFiltered);
#else // (LIBAVCODEC_VERSION_MAJOR < 58)
            av_packet_free(&pktFiltered);
#endif // (LIBAVCODEC_VERSION_MAJOR < 58)
            pktFiltered = nullptr;
        }

        av_bsf_free(&bsfc);

        if (fmtc) {
            avformat_close_input(&fmtc);
            avformat_free_context(fmtc);
            fmtc = nullptr;
        }

        if (avioc) {
             av_freep(&avioc->buffer);
             av_freep(&avioc);
         }
    }

public:
    static VkResult Create(const char *pFilePath,
                           VkVideoCodecOperationFlagBitsKHR codecType,
                           bool,
                           int32_t,
                           int32_t,
                           int32_t,
                           VkSharedBaseObj<FFmpegDemuxer>& ffmpegDemuxer)
    {
        enum AVCodecID videoCodecId = AV_CODEC_ID_NONE;

        if (codecType != VK_VIDEO_CODEC_OPERATION_NONE_KHR) {
            if (codecType == VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR) {
                videoCodecId = AV_CODEC_ID_H264;
            } else if (codecType == VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR) {
                videoCodecId = AV_CODEC_ID_HEVC;
            } else if (codecType == VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR) {
                videoCodecId = AV_CODEC_ID_AV1;
            } else if (codecType == VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR) {
                videoCodecId = AV_CODEC_ID_VP9;
            }
        }

        VkSharedBaseObj<FFmpegDemuxer> demuxer(new FFmpegDemuxer(pFilePath, videoCodecId));

        if (!demuxer) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }

        int status = demuxer->Initialize();
        // Raw SHVC can be mistaken for G.729 BIT audio when the HEVC probe sees
        // enhancement-layer NAL units. Honor the requested codec after a weak probe fails.
        if (status < 0 && videoCodecId == AV_CODEC_ID_HEVC &&
            (!demuxer->fmtc || demuxer->fmtc->probe_score <= AVPROBE_SCORE_EXTENSION)) {
            if (const AVInputFormat *hevcFormat = av_find_input_format("hevc")) {
                demuxer = VkSharedBaseObj<FFmpegDemuxer>(new FFmpegDemuxer(pFilePath, videoCodecId, hevcFormat));
                status = demuxer ? demuxer->Initialize() : -1;
            }
        }

        if (status < 0) {
            return VK_ERROR_INITIALIZATION_FAILED;
        }
        ffmpegDemuxer = demuxer;
        return VK_SUCCESS;
    }

    VkVideoCodecOperationFlagBitsKHR FFmpegToVkCodecOperation(AVCodecID id) const {
        switch (id) {
        case AV_CODEC_ID_MPEG1VIDEO : assert(false); return VkVideoCodecOperationFlagBitsKHR(0);
        case AV_CODEC_ID_MPEG2VIDEO : assert(false); return VkVideoCodecOperationFlagBitsKHR(0);
        case AV_CODEC_ID_MPEG4      : assert(false); return VkVideoCodecOperationFlagBitsKHR(0);
        case AV_CODEC_ID_VC1        : assert(false); return VkVideoCodecOperationFlagBitsKHR(0);
        case AV_CODEC_ID_H264       : return VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
        case AV_CODEC_ID_HEVC       : return VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR;
        case AV_CODEC_ID_VP8        : assert(false); return VkVideoCodecOperationFlagBitsKHR(0);
        case AV_CODEC_ID_VP9        : return VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR;
        case AV_CODEC_ID_AV1        : return VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR;
        case AV_CODEC_ID_MJPEG      : assert(false); return VkVideoCodecOperationFlagBitsKHR(0);
        default                     : assert(false); return VkVideoCodecOperationFlagBitsKHR(0);
        }
    }

    virtual VkVideoCodecOperationFlagBitsKHR GetVideoCodec() const
    {
        return FFmpegToVkCodecOperation(videoCodec);
    }

    virtual VkVideoComponentBitDepthFlagsKHR GetLumaBitDepth() const
    {
        switch (codedLumaBitDepth) {
        case 8:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
            break;
        case 10:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
            break;
        case 12:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR;
            break;
        default:
            // 9, 14, 16 bits and friends are real formats with no
            // VkVideoComponentBitDepthFlagBitsKHR to name them. Report INVALID and let
            // the capability query reject the profile -- not an assert, which aborts a
            // debug build on a legitimate input and disappears entirely under NDEBUG.
            LOG_S_ERROR << "Unsupported luma bit depth: " << codedLumaBitDepth << std::endl;
        }
        return VK_VIDEO_COMPONENT_BIT_DEPTH_INVALID_KHR;
    }

    virtual VkVideoComponentBitDepthFlagsKHR GetChromaBitDepth() const
    {
        switch (codedChromaBitDepth) {
        case 8:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_8_BIT_KHR;
            break;
        case 10:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_10_BIT_KHR;
            break;
        case 12:
            return VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR;
            break;
        default:
            // 9, 14, 16 bits and friends are real formats with no
            // VkVideoComponentBitDepthFlagBitsKHR to name them. Report INVALID and let
            // the capability query reject the profile -- not an assert, which aborts a
            // debug build on a legitimate input and disappears entirely under NDEBUG.
            LOG_S_ERROR << "Unsupported chroma bit depth: " << codedChromaBitDepth << std::endl;
        }
        return VK_VIDEO_COMPONENT_BIT_DEPTH_INVALID_KHR;
    }

    virtual VkVideoChromaSubsamplingFlagsKHR GetChromaSubsampling() const
    {
        // Derived from ffmpeg's own pixel-format descriptor rather than a hand-written
        // AV_PIX_FMT_* list. Such a list is one missing entry away from a wrong answer:
        // an unlisted 4:2:2 high-bit-depth format (AV_PIX_FMT_YUV422P10LE, YUV422P12LE)
        // falls through to a default that returns some other subsampling entirely, and
        // that wrong-but-plausible answer propagates into the video profile and the
        // display format. log2_chroma_w/h are defined for every pixel format ffmpeg
        // knows, so this cannot go stale as formats are added.
        const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(format);
        if (desc == nullptr) {
            LOG_S_ERROR << "Unknown pixel format: " << format << std::endl;
            return VK_VIDEO_CHROMA_SUBSAMPLING_INVALID_KHR;
        }

        if (desc->nb_components < 3) {
            return VK_VIDEO_CHROMA_SUBSAMPLING_MONOCHROME_BIT_KHR;
        }

        // Planar RGB (e.g. AV_PIX_FMT_GBRP12LE, which HEVC RExt 4:4:4 decodes to) reports
        // log2_chroma_w/h of 0/0 and so lands on 4:4:4 here -- the same treatment the
        // Codec SDK's demuxer gives it.
        if ((desc->log2_chroma_w == 1) && (desc->log2_chroma_h == 1)) {
            return VK_VIDEO_CHROMA_SUBSAMPLING_420_BIT_KHR;
        }
        if ((desc->log2_chroma_w == 1) && (desc->log2_chroma_h == 0)) {
            return VK_VIDEO_CHROMA_SUBSAMPLING_422_BIT_KHR;
        }
        if ((desc->log2_chroma_w == 0) && (desc->log2_chroma_h == 0)) {
            return VK_VIDEO_CHROMA_SUBSAMPLING_444_BIT_KHR;
        }

        // 4:1:1 / 4:1:0 and friends: real, but no VkVideoChromaSubsamplingFlagBitsKHR
        // for them. Report INVALID so the profile query fails loudly rather than
        // proceeding under a chroma geometry we made up.
        LOG_S_ERROR << "Unsupported chroma subsampling (log2 chroma w=" << (int)desc->log2_chroma_w
                  << " h=" << (int)desc->log2_chroma_h << ") for pixel format "
                  << format << " (" << desc->name << ")" << std::endl;
        return VK_VIDEO_CHROMA_SUBSAMPLING_INVALID_KHR;
    }

    virtual uint32_t GetProfileIdc() const
    {
        switch ((uint32_t)FFmpegToVkCodecOperation(videoCodec)) {
            case VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR:
            {
                switch(profile) {
                    case STD_VIDEO_H264_PROFILE_IDC_BASELINE:
                    case STD_VIDEO_H264_PROFILE_IDC_MAIN:
                    case STD_VIDEO_H264_PROFILE_IDC_HIGH:
                    case STD_VIDEO_H264_PROFILE_IDC_HIGH_444_PREDICTIVE:
                        break;
                    default:
                        // Unknown/invalid H.264 profile from FFmpeg (e.g., profile=0 for
                        // some streams). Default to High which is a superset of all lower
                        // profiles and handles Baseline/Main/interlaced content correctly.
                        LOG_S_WARN << "Unknown H.264 profile_idc=" << profile
                                  << " from demuxer, defaulting to HIGH (100)" << std::endl;
                        return STD_VIDEO_H264_PROFILE_IDC_HIGH;
                }
            }
            break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_H265_BIT_KHR:
            {
                switch(profile) {
                    case STD_VIDEO_H265_PROFILE_IDC_MAIN:
                    case STD_VIDEO_H265_PROFILE_IDC_MAIN_10:
                    case STD_VIDEO_H265_PROFILE_IDC_MAIN_STILL_PICTURE:
                    case STD_VIDEO_H265_PROFILE_IDC_FORMAT_RANGE_EXTENSIONS:
                    case STD_VIDEO_H265_PROFILE_IDC_SCC_EXTENSIONS:
                        break;
                    default:
                        // Unknown/invalid H.265 profile from FFmpeg (e.g., profile=0 for
                        // raw .265 files without container metadata). Default to Main.
                        LOG_S_WARN << "Unknown H.265 profile_idc=" << profile
                                  << " from demuxer, defaulting to MAIN (1)" << std::endl;
                        return STD_VIDEO_H265_PROFILE_IDC_MAIN;
                }
            }
            break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_AV1_BIT_KHR:
            {
                switch(profile) {
                    case STD_VIDEO_AV1_PROFILE_MAIN:
                    case STD_VIDEO_AV1_PROFILE_HIGH:
                    case STD_VIDEO_AV1_PROFILE_PROFESSIONAL:
                        break;
                    default:
                        LOG_S_WARN << "Unknown AV1 profile=" << profile
                                  << " from demuxer, defaulting to MAIN (0)" << std::endl;
                        return STD_VIDEO_AV1_PROFILE_MAIN;
                }
            }
            break;
            case VK_VIDEO_CODEC_OPERATION_DECODE_VP9_BIT_KHR:
            {
                switch(profile) {
                    case STD_VIDEO_VP9_PROFILE_0:
                    case STD_VIDEO_VP9_PROFILE_1:
                    case STD_VIDEO_VP9_PROFILE_2:
                    case STD_VIDEO_VP9_PROFILE_3:
                        break;
                    default:
                        LOG_S_ERROR << "Invalid VP9 profile: " << profile << std::endl;
                }
            }
            break;
            default:
                LOG_S_ERROR << "Invalid codec type: " << FFmpegToVkCodecOperation(videoCodec) << std::endl;
        }
        return (uint32_t)profile;
    }

    virtual int GetWidth()  const {
        return codedWidth;
    }
    virtual int GetHeight()  const {
        return codedHeight;
    }
    virtual int GetBitDepth()  const {
        return codedLumaBitDepth;
    }

    virtual bool IsStreamDemuxerEnabled() const { return isStreamDemuxer; }
    virtual bool HasFramePreparser() const { return true; }

    virtual int64_t DemuxFrame(const uint8_t **ppVideo) {

        if (!fmtc) {
            return -1;
        }

        if (pPkt->data) {
            av_packet_unref(pPkt);
        }

        int e = 0;
        while ((e = av_read_frame(fmtc, pPkt)) >= 0 && pPkt->stream_index != videoStream) {
            av_packet_unref(pPkt);
        }
        if (e < 0) {
            return e;
        }

        if (isStreamDemuxer) {
            if (pktFiltered->data) {
                av_packet_unref(pktFiltered);
            }
            ck(av_bsf_send_packet(bsfc, pPkt));
            ck(av_bsf_receive_packet(bsfc, pktFiltered));
            *ppVideo = pktFiltered->data;
            return pktFiltered->size;
        } else {
            *ppVideo = pPkt->data;
            return pPkt->size;
        }
    }

    virtual int64_t ReadBitstreamData(const uint8_t**, int64_t) {
        return -1;
    }

    static int ReadPacket(void *opaque, uint8_t *pBuf, int nBuf) {
        return ((DataProvider *)opaque)->GetData(pBuf, nBuf);
    }

    virtual void Rewind()
    {
        av_seek_frame(fmtc, videoStream, 0, isStreamDemuxer ? AVSEEK_FLAG_ANY : AVSEEK_FLAG_BYTE);
    }

    virtual void DumpStreamParameters() const {

        LOG_S_INFO << "Width: "    << codedWidth << std::endl;
        LOG_S_INFO << "Height: "   << codedHeight <<  std::endl;
        LOG_S_INFO << "BitDepth: " << codedLumaBitDepth << std::endl;
        LOG_S_INFO << "Profile: "  << profile << std::endl;
        LOG_S_INFO << "Level: "    << level << std::endl;
        LOG_S_INFO << "Aspect Ration: "    << (float)sample_aspect_ratio.num / sample_aspect_ratio.den << std::endl;

        static const char* FieldOrder[] = {
            "UNKNOWN",
            "PROGRESSIVE",
            "TT: Top coded_first, top displayed first",
            "BB: Bottom coded first, bottom displayed first",
            "TB: Top coded first, bottom displayed first",
            "BT: Bottom coded first, top displayed first",
        };
        LOG_S_INFO << "Field Order: "    << FieldOrder[field_order] << std::endl;

        static const char* ColorRange[] = {
            "UNSPECIFIED",
            "MPEG: the normal 219*2^(n-8) MPEG YUV ranges",
            "JPEG: the normal     2^n-1   JPEG YUV ranges",
            "NB: Not part of ABI",
        };
        LOG_S_INFO << "Color Range: "    << ColorRange[colorRange] << std::endl;

        static const char* ColorPrimaries[] = {
            "RESERVED0",
            "BT709: also ITU-R BT1361 / IEC 61966-2-4 / SMPTE RP177 Annex B",
            "UNSPECIFIED",
            "RESERVED",
            "BT470M: also FCC Title 47 Code of Federal Regulations 73.682 (a)(20)",

            "BT470BG: also ITU-R BT601-6 625 / ITU-R BT1358 625 / ITU-R BT1700 625 PAL & SECAM",
            "SMPTE170M: also ITU-R BT601-6 525 / ITU-R BT1358 525 / ITU-R BT1700 NTSC",
            "SMPTE240M: also ITU-R BT601-6 525 / ITU-R BT1358 525 / ITU-R BT1700 NTSC",
            "FILM: colour filters using Illuminant C",
            "BT2020: ITU-R BT2020",
            "SMPTE428: SMPTE ST 428-1 (CIE 1931 XYZ)",
            "SMPTE431: SMPTE ST 431-2 (2011) / DCI P3",
            "SMPTE432: SMPTE ST 432-1 (2010) / P3 D65 / Display P3",
            "JEDEC_P22: JEDEC P22 phosphors",
            "NB: Not part of ABI",
        };
        LOG_S_INFO << "Color Primaries: "    << ColorPrimaries[colorPrimaries] << std::endl;

        static const char* ColorTransferCharacteristic[] = {
            "RESERVED0",
            "BT709: also ITU-R BT1361",
            "UNSPECIFIED",
            "RESERVED",
            "GAMMA22:  also ITU-R BT470M / ITU-R BT1700 625 PAL & SECAM",
            "GAMMA28:  also ITU-R BT470BG",
            "SMPTE170M:  also ITU-R BT601-6 525 or 625 / ITU-R BT1358 525 or 625 / ITU-R BT1700 NTSC",
            "SMPTE240M",
            "LINEAR:  Linear transfer characteristics",
            "LOG: Logarithmic transfer characteristic (100:1 range)",
            "LOG_SQRT: Logarithmic transfer characteristic (100 * Sqrt(10) : 1 range)",
            "IEC61966_2_4: IEC 61966-2-4",
            "BT1361_ECG: ITU-R BT1361 Extended Colour Gamut",
            "IEC61966_2_1: IEC 61966-2-1 (sRGB or sYCC)",
            "BT2020_10: ITU-R BT2020 for 10-bit system",
            "BT2020_12: ITU-R BT2020 for 12-bit system",
            "SMPTE2084: SMPTE ST 2084 for 10-, 12-, 14- and 16-bit systems",
            "SMPTE428:  SMPTE ST 428-1",
            "ARIB_STD_B67:  ARIB STD-B67, known as Hybrid log-gamma",
            "NB: Not part of ABI",
        };
        LOG_S_INFO << "Color Transfer Characteristic: "    << ColorTransferCharacteristic[colorTransferCharacteristics] << std::endl;

        static const char* ColorSpace[] = {
            "RGB:   order of coefficients is actually GBR, also IEC 61966-2-1 (sRGB)",
            "BT709:   also ITU-R BT1361 / IEC 61966-2-4 xvYCC709 / SMPTE RP177 Annex B",
            "UNSPECIFIED",
            "RESERVED",
            "FCC:  FCC Title 47 Code of Federal Regulations 73.682 (a)(20)",
            "BT470BG:  also ITU-R BT601-6 625 / ITU-R BT1358 625 / ITU-R BT1700 625 PAL & SECAM / IEC 61966-2-4 xvYCC601",
            "SMPTE170M:  also ITU-R BT601-6 525 / ITU-R BT1358 525 / ITU-R BT1700 NTSC",
            "SMPTE240M:  functionally identical to above",
            "YCGCO:  Used by Dirac / VC-2 and H.264 FRext, see ITU-T SG16",
            "BT2020_NCL:  ITU-R BT2020 non-constant luminance system",
            "BT2020_CL:  ITU-R BT2020 constant luminance system",
            "SMPTE2085:  SMPTE 2085, Y'D'zD'x",
            "CHROMA_DERIVED_NCL:  Chromaticity-derived non-constant luminance system",
            "CHROMA_DERIVED_CL:  Chromaticity-derived constant luminance system",
            "ICTCP:  ITU-R BT.2100-0, ICtCp",
            "NB:  Not part of ABI",
        };
        LOG_S_INFO << "Color Space: "    << ColorSpace[colorSpace] << std::endl;

        static const char* ChromaLocation[] = {
            "UNSPECIFIED",
            "LEFT: MPEG-2/4 4:2:0, H.264 default for 4:2:0",
            "CENTER: MPEG-1 4:2:0, JPEG 4:2:0, H.263 4:2:0",
            "TOPLEFT: ITU-R 601, SMPTE 274M 296M S314M(DV 4:1:1), mpeg2 4:2:2",
            "TOP",
            "BOTTOMLEFT",
            "BOTTOM",
            "NB:Not part of ABI",
        };
        LOG_S_INFO << "Chroma Location: "    << ChromaLocation[chromaLocation] << std::endl;
    }

private:
    AVFormatContext *fmtc = NULL;
    AVIOContext *avioc = NULL;
    AVPacket *pPkt, *pktFiltered;
    AVBSFContext *bsfc = NULL;

    int videoStream;
    bool isStreamDemuxer;
    AVCodecID videoCodec;
    int codedWidth, codedHeight, codedLumaBitDepth, codedChromaBitDepth;

    AVPixelFormat format;
    /**
     * Codec-specific bitstream restrictions that the stream conforms to.
     */
    int profile;
    int level;

    /**
     * Video only. The aspect ratio (width / height) which a single pixel
     * should have when displayed.
     *
     * When the aspect ratio is unknown / undefined, the numerator should be
     * set to 0 (the denominator may have any value).
     */
    AVRational sample_aspect_ratio;

    /**
     * Video only. The order of the fields in interlaced video.
     */
    enum AVFieldOrder                  field_order;

    /**
     * Video only. Additional colorspace characteristics.
     */
    enum AVColorRange                  colorRange;
    enum AVColorPrimaries              colorPrimaries;
    enum AVColorTransferCharacteristic colorTransferCharacteristics;
    enum AVColorSpace                  colorSpace;
    enum AVChromaLocation              chromaLocation;

};

VkResult FFmpegDemuxerCreate(const char *pFilePath,
                             VkVideoCodecOperationFlagBitsKHR codecType,
                             bool requiresStreamDemuxing,
                             int32_t defaultWidth,
                             int32_t defaultHeight,
                             int32_t defaultBitDepth,
                             VkSharedBaseObj<VideoStreamDemuxer>& videoStreamDemuxer)
{
    VkSharedBaseObj<FFmpegDemuxer> ffmpegDemuxer;
    VkResult result = FFmpegDemuxer::Create(pFilePath,
                                            codecType,
                                            requiresStreamDemuxing,
                                            defaultWidth,
                                            defaultHeight,
                                            defaultBitDepth,
                                            ffmpegDemuxer);
    if (result == VK_SUCCESS) {
        videoStreamDemuxer = ffmpegDemuxer;
    }

    return result;
}
