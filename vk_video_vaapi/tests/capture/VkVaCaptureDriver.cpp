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
 * vulkan_capture_drv_video.so: the VA driver core with a fixed capability table and no device.
 *
 * It accepts every picture and decodes nothing. With VULKAN_VA_CAPTURE_DIR set it records what a VA
 * client sends, for the device-free translator tests:
 *
 *   LIBVA_DRIVER_NAME=vulkan_capture LIBVA_DRIVERS_PATH=<build>/vk_video_vaapi \
 *   VULKAN_VA_CAPTURE_DIR=<dir> ffmpeg -hwaccel vaapi -hwaccel_device /dev/dri/renderD128 \
 *       -hwaccel_output_format vaapi -i <stream> -f null -
 *
 * libva opens the render node only to hand the driver its file descriptor; this driver never uses it.
 * The vendor string is one FFmpeg applies no driver quirks to, so a capture holds what FFmpeg sends
 * the Vulkan driver.
 *
 * Encode: the configurations of a recorded RTX 5080 (VkVaRecordedProbes.h), through the mapping the
 * device driver uses. Nothing is encoded: a coded buffer maps to one segment holding the packed
 * headers of the last picture that named it, and a picture written into a surface (vaPutImage) is
 * recorded as the hash of its planes.
 *
 * Video processing: the configuration the device driver offers with surfaces of every Y'CbCr format
 * (VkVaVideoProc.h). Nothing is processed.
 */

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_enc_av1.h>
#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>

#include <cstring>
#include <memory>
#include <vector>

#include "VkVaDriver.h"
#include "VkVaEncodeCaps.h"
#include "VkVaPixelLayout.h"
#include "VkVaRecordedProbes.h"
#include "VkVaVideoFormat.h"
#include "VkVaVideoProc.h"

namespace vk {
namespace video {
namespace vaapi {
namespace {

VkVaProfileCaps Decode(VAProfile profile, uint32_t rtFormats) {
    VkVaProfileCaps caps;
    caps.profile = profile;
    caps.entrypoint = VAEntrypointVLD;
    caps.rtFormats = rtFormats;
    for (const VkVaVideoFormat& video : kVkVaVideoFormats) {
        for (const uint32_t fourcc : VkVaSurfaceFourccs(rtFormats & video.rtFormat)) {
            caps.fourccs.emplace_back(video.rtFormat, fourcc);
        }
    }
    caps.maxWidth = 8192;
    caps.maxHeight = 8192;
    return caps;
}

// The coded buffer an encode picture names, from its picture parameters; VA_INVALID_ID when they are
// too short or the profile has no encode.
template <typename PictureParameters>
VABufferID CodedBufferIn(const VkVaBuffer& buffer) {
    PictureParameters parameters;
    if (buffer.Size() < sizeof(parameters)) {
        return VA_INVALID_ID;
    }
    memcpy(&parameters, buffer.data.data(), sizeof(parameters));
    return parameters.coded_buf;
}

VABufferID CodedBufferOf(VAProfile profile, const VkVaBuffer& pictureParameters) {
    if (VkVaIsH264Profile(profile)) {
        return CodedBufferIn<VAEncPictureParameterBufferH264>(pictureParameters);
    }
    if (VkVaIsH265Profile(profile)) {
        return CodedBufferIn<VAEncPictureParameterBufferHEVC>(pictureParameters);
    }
    return (profile == VAProfileAV1Profile0) ? CodedBufferIn<VAEncPictureParameterBufferAV1>(pictureParameters) : VA_INVALID_ID;
}

// A coded buffer: the segment it maps to. Its bytes are the packed headers of the last picture that
// named the buffer, in call order; a buffer no picture named maps to an empty segment.
class CodedBufferState final : public VkVaBackendState {
   public:
    std::vector<uint8_t> bytes;
    VACodedBufferSegment segment = {};
};

// VkVaTraceHash64 of a rectangle of a two-plane 4:2:0 image (NV12, P010): the luma rows, then the
// interleaved chroma rows, each without its padding. 0 for a layout this does not hash.
uint64_t HashPlanes(const VkVaImage& image, int x, int y, uint32_t width, uint32_t height) {
    const VAImage& va = image.image;
    const uint32_t bytesPerSample = (va.format.fourcc == VA_FOURCC_NV12) ? 1 : (va.format.fourcc == VA_FOURCC_P010) ? 2 : 0;
    if ((bytesPerSample == 0) || !image.buffer || (x < 0) || (y < 0)) {
        return 0;
    }
    const std::vector<uint8_t>& data = image.buffer->data;
    uint64_t hash = kVkVaTraceHashSeed;
    // Luma: height rows of width samples; chroma: half the rows, CbCr pairs covering the width.
    const uint32_t rows[2] = {height, (height + (y & 1) + 1) / 2};
    const uint32_t firstRow[2] = {static_cast<uint32_t>(y), static_cast<uint32_t>(y) / 2};
    const uint32_t rowBytes[2] = {width * bytesPerSample, ((width + (x & 1) + 1) / 2) * 2 * bytesPerSample};
    const uint32_t firstByte[2] = {static_cast<uint32_t>(x) * bytesPerSample, (static_cast<uint32_t>(x) / 2) * 2 * bytesPerSample};
    for (uint32_t plane = 0; plane < 2; plane++) {
        for (uint32_t row = 0; row < rows[plane]; row++) {
            const uint64_t offset =
                va.offsets[plane] + static_cast<uint64_t>(firstRow[plane] + row) * va.pitches[plane] + firstByte[plane];
            if (offset + rowBytes[plane] > data.size()) {
                return 0;
            }
            hash = VkVaTraceHash64(hash, data.data() + offset, rowBytes[plane]);
        }
    }
    return hash;
}

class VkVaCaptureBackend final : public VkVaBackend {
   public:
    VkVaCaptureBackend() {
        constexpr uint32_t nv12 = VA_RT_FORMAT_YUV420;
        constexpr uint32_t p010 = VA_RT_FORMAT_YUV420_10;
        constexpr uint32_t deep422 = VA_RT_FORMAT_YUV422 | VA_RT_FORMAT_YUV422_10;
        constexpr uint32_t deep444 = VA_RT_FORMAT_YUV444 | VA_RT_FORMAT_YUV444_10;
        m_caps.vendor = "Vulkan Video VA-API driver " VKVA_VERSION_STRING " capture, no device";
        m_caps.pciId = 0x10de2c02;  // the RTX 5080's, as the encoders below
        m_caps.configs = {
            Decode(VAProfileH264ConstrainedBaseline, nv12),
            Decode(VAProfileH264Main, nv12),
            Decode(VAProfileH264High, nv12),
            Decode(VkVaProfileH264High10, p010),
            Decode(VkVaProfileH264High422, deep422),
            Decode(VAProfileHEVCMain, nv12),
            // Chromium requires VA_RT_FORMAT_YUV420 among the RT formats of H.265 Main10 and AV1
            // Profile 0, and creates its Main10 configuration with it. 10-bit pictures still decode
            // into P010 surfaces only.
            Decode(VAProfileHEVCMain10, nv12 | p010),
            Decode(VAProfileHEVCMain12, VA_RT_FORMAT_YUV420_12),
            Decode(VAProfileHEVCMain422_10, deep422),
            Decode(VAProfileHEVCMain422_12, deep422 | VA_RT_FORMAT_YUV422_12),
            Decode(VAProfileHEVCMain444, VA_RT_FORMAT_YUV444),
            Decode(VAProfileHEVCMain444_10, deep444),
            Decode(VAProfileHEVCMain444_12, deep444 | VA_RT_FORMAT_YUV444_12),
            Decode(VAProfileVP9Profile0, nv12),
            Decode(VAProfileVP9Profile2, p010),
            Decode(VAProfileAV1Profile0, nv12 | p010),
        };
        uint32_t yuvRtFormats = 0;
        for (const VkVaVideoFormat& video : kVkVaVideoFormats) {
            const std::vector<VAImageFormat> formats = VkVaImageFormats(video.rtFormat);
            m_caps.imageFormats.insert(m_caps.imageFormats.end(), formats.begin(), formats.end());
            yuvRtFormats |= video.rtFormat;
        }
        m_caps.maxSurfaceWidth = 8192;
        m_caps.maxSurfaceHeight = 8192;
        const std::vector<VkVaEncodeProbe> probes = VkVaRtx5080EncodeProbes();
        for (const auto& [profile, entrypoint] : VkVaEncodeConfigurations()) {
            VkVaProfileCaps caps;
            if (VkVaEncodeProfileCaps(profile, entrypoint, probes, &caps)) {
                m_caps.configs.push_back(std::move(caps));
            }
        }
        m_caps.configs.push_back(VkVaVideoProcProfileCaps(yuvRtFormats, true, m_caps.maxSurfaceWidth, m_caps.maxSurfaceHeight));
        for (const uint32_t fourcc : {VA_FOURCC_RGBA, VA_FOURCC_RGBX, VA_FOURCC_BGRA, VA_FOURCC_BGRX}) {
            m_caps.imageFormats.push_back(VkVaProcImageFormat(fourcc));
        }
    }

    const VkVaCapabilities& Capabilities() const override { return m_caps; }

    VAStatus CreateSurface(VkVaSurface&, const VkVaSurfaceRequest& request) override {
        // A capture has no memory to import or export.
        return (request.memoryType == VA_SURFACE_ATTRIB_MEM_TYPE_VA) ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_UNSUPPORTED_MEMORY_TYPE;
    }
    VAStatus CreateContext(VkVaContext&) override { return VA_STATUS_SUCCESS; }
    VAStatus EndPicture(VkVaContext& context, const VkVaPicture& picture) override {
        const VAEntrypoint entrypoint = context.config->entrypoint;
        if ((entrypoint != VAEntrypointEncSlice) && (entrypoint != VAEntrypointEncSliceLP)) {
            return VA_STATUS_SUCCESS;
        }
        // The coded buffer the picture names takes the picture's packed headers.
        std::shared_ptr<VkVaBuffer> coded;
        std::vector<uint8_t> headers;
        for (const std::shared_ptr<VkVaBuffer>& buffer : picture.buffers) {
            if (buffer->type == VAEncPictureParameterBufferType) {
                coded = driver->buffers.Find(CodedBufferOf(context.config->profile, *buffer));
            } else if (buffer->type == VAEncPackedHeaderDataBufferType) {
                headers.insert(headers.end(), buffer->data.begin(), buffer->data.begin() + buffer->Size());
            }
        }
        if (coded && (coded->type == VAEncCodedBufferType) && coded->backend) {
            static_cast<CodedBufferState*>(coded->backend.get())->bytes = std::move(headers);
        }
        return VA_STATUS_SUCCESS;
    }
    VAStatus SyncSurface(VASurfaceID, VkVaSurface&, uint64_t) override { return VA_STATUS_SUCCESS; }
    VAStatus QuerySurfaceStatus(VASurfaceID, VkVaSurface&, VASurfaceStatus* status) override {
        *status = VASurfaceReady;
        return VA_STATUS_SUCCESS;
    }
    void DestroySurface(VASurfaceID, VkVaSurface&) override {}
    void DestroyContext(VAContextID, VkVaContext&) override {}

    VAStatus PutImage(VASurfaceID id, VkVaSurface&, VkVaImage& image, int srcX, int srcY, uint32_t width, uint32_t height, int,
                      int) override {
        if (driver->capture.IsOpen()) {
            VkVaTraceRecord record;
            record.kind = VkVaTraceKind::Upload;
            record.target = id;
            record.fourcc = image.image.format.fourcc;
            record.width = width;
            record.height = height;
            record.hash = HashPlanes(image, srcX, srcY, width, height);
            driver->capture.Write(record);
        }
        return VA_STATUS_SUCCESS;
    }

    VAStatus CreateCodedBuffer(VkVaContext&, VkVaBuffer& buffer) override {
        buffer.backend = std::make_unique<CodedBufferState>();
        return VA_STATUS_SUCCESS;
    }
    VAStatus MapCodedBuffer(VkVaBuffer& buffer, void** segments) override {
        CodedBufferState* state = static_cast<CodedBufferState*>(buffer.backend.get());
        state->segment = {};
        state->segment.size = static_cast<uint32_t>(state->bytes.size());
        state->segment.buf = state->bytes.data();
        *segments = &state->segment;
        return VA_STATUS_SUCCESS;
    }

   private:
    VkVaCapabilities m_caps;
};

VAStatus InitCapture(VADriverContextP ctx) { return VkVaDriver::Initialize(ctx, std::make_unique<VkVaCaptureBackend>()); }

}  // namespace
}  // namespace vaapi
}  // namespace video
}  // namespace vk

extern "C" {

__attribute__((visibility("default"))) VAStatus __vaDriverInit_1_0(VADriverContextP ctx);
__attribute__((visibility("default"))) VAStatus __vaDriverInit_1_0(VADriverContextP ctx) {
    return vk::video::vaapi::InitCapture(ctx);
}

#if VA_MINOR_VERSION > 0
__attribute__((visibility("default"))) VAStatus VKVA_DRIVER_INIT_CURRENT(VADriverContextP ctx);
__attribute__((visibility("default"))) VAStatus VKVA_DRIVER_INIT_CURRENT(VADriverContextP ctx) {
    return vk::video::vaapi::InitCapture(ctx);
}
#endif

}  // extern "C"

#endif  // VA_API_SUPPORT
