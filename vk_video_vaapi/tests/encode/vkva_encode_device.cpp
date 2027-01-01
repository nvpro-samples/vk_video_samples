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
 * vkva_encode_device.cpp: encodes a VA encode capture on a GPU through the encode context. Each
 * picture of the capture goes through its codec's translator, and its input surface holds the
 * source frame whose hash the surface's last upload record names; the encode context encodes the
 * packet and the tool writes the coded pictures as a stream: Annex B for H.264 and H.265, IVF for
 * AV1. The source is the raw 4:2:0 8-bit file the capture's client read (FFmpeg's -f rawvideo
 * -pix_fmt yuv420p input). Each encode signals a timeline semaphore of the tool's as the input's
 * signal semaphore, as a VA driver's encode signals the timeline it records the surface's access
 * with; a picture whose semaphore does not reach its value fails.
 *
 * An AV1 frame the client encodes hidden (show_frame 0) is shown as the client shows it, by a frame
 * header with show_existing_frame that the client writes itself and VA never sees: the tool writes
 * one, in an IVF frame of its own, once the frames before the hidden one in display order are in the
 * stream.
 *
 * It opens the GPU.
 *
 *   vkva-encode-device <capture> --source <file> --size WxH --out <stream> [--source-format yuv420p|p010]
 *       [--device-id 0xNNNN] [--depth N] [--validate] [--report <file>]
 *
 * --source-format p010: the source holds the frames as the client's P010 surfaces held them (for
 * example FFmpeg's -vf format=p010le of the 8-bit source), so they match whatever 10-bit conversion
 * the client used.
 *
 * --depth: pictures submitted before the first is waited for (1 to 8, default 4).
 * --report: one line per picture: its index, source frame, status, prefix and coded bytes.
 * Exit status 0 when every picture encodes, 1 when one does not, 2 for a usage error.
 *
 *   vkva-encode-device <capture> --source <file> --size WxH --faults [--device-id 0xNNNN] [--validate] [--report <file>]
 *
 * --faults runs scenarios on the capture's first pictures instead of encoding it: the formats and
 * packets the encode context refuses, and the device's failures (an entry point of the device
 * context's dispatch table returns an error once) while it configures, records, submits and reads
 * the output, each followed by the picture the context codes next; the input's signal semaphore
 * with a coded and a refused picture; and the input's holder, which the context keeps while the
 * encode reads the input. It prints PASS or FAIL for each
 * (--report gets the same lines) and exits 1 when one fails.
 */

#if VA_API_SUPPORT

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "VkCodecUtils/Helpers.h"
#include "VkCodecUtils/VkBufferResource.h"
#include "VkCodecUtils/VulkanCommandBufferPool.h"
#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkCodecUtils/VulkanVideoImagePool.h"
#include "VkVaEncodeCapture.h"
#include "VkVaTrace.h"
#include "vkvideo_encoder/VkVideoEncodeContext.h"

using namespace vk::video::vaapi;
namespace enc = vk::video::enc;

namespace {

// The source: raw 4:2:0 frames, 8-bit planar (yuv420p) or P010 as a surface holds it, and each
// frame's hash as a surface of a format holds it. An 8-bit source matches NV12 surfaces exactly and
// P010 surfaces in either of FFmpeg's 8-to-10-bit scalings; a P010 source matches P010 surfaces
// however the client converted it.
class Source {
   public:
    bool Open(const char* path, uint32_t width, uint32_t height, bool p010, std::string* error) {
        m_width = width;
        m_height = height;
        m_p010 = p010;
        FILE* file = fopen(path, "rb");
        if (file == nullptr) {
            *error = std::string("cannot open the source ") + path + ": " + strerror(errno);
            return false;
        }
        const size_t frameBytes = FrameBytes();
        std::vector<uint8_t> frame(frameBytes);
        while (fread(frame.data(), 1, frameBytes, file) == frameBytes) {
            m_frames.push_back(frame);
        }
        fclose(file);
        if (m_frames.empty()) {
            *error = std::string("the source ") + path + " has no whole frame of that size";
            return false;
        }
        return true;
    }

    size_t FrameBytes() const { return size_t(m_width) * m_height * 3 / 2 * (m_p010 ? 2 : 1); }

    // The frame a surface holds after an upload of hash in fourcc; -1 for none.
    int32_t FrameOf(uint32_t fourcc, uint64_t hash) {
        std::map<uint64_t, int32_t>& hashes = m_hashes[fourcc];
        if (hashes.empty()) {
            for (size_t i = 0; i < m_frames.size(); i++) {
                for (uint32_t variant = 0; variant < Variants(fourcc); variant++) {
                    hashes.emplace(Hash(i, fourcc, variant), static_cast<int32_t>(i));
                }
            }
        }
        const auto found = hashes.find(hash);
        return (found != hashes.end()) ? found->second : -1;
    }

    // Frame index as surface planes of the format, at width x height samples, the edges replicated:
    // NV12, or P010 (an 8-bit source's samples in the high byte).
    void Planes(size_t index, VkFormat format, uint32_t width, uint32_t height, uint8_t* out) const {
        const bool p010 = (format == VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16);
        uint8_t* dst = out;
        if (m_p010) {
            // Two-byte samples: luma rows, then interleaved chroma rows, each m_width samples wide.
            const uint8_t* y = m_frames[index].data();
            const uint8_t* uv = y + size_t(m_width) * m_height * 2;
            for (uint32_t row = 0; row < height; row++) {
                const uint8_t* src = y + size_t(std::min(row, m_height - 1)) * m_width * 2;
                for (uint32_t col = 0; col < width; col++) {
                    const size_t at = size_t(std::min(col, m_width - 1)) * 2;
                    *dst++ = src[at];
                    *dst++ = src[at + 1];
                }
            }
            for (uint32_t row = 0; row < height / 2; row++) {
                const uint8_t* src = uv + size_t(std::min(row, m_height / 2 - 1)) * m_width * 2;
                for (uint32_t col = 0; col < width / 2; col++) {
                    const size_t at = size_t(std::min(col, m_width / 2 - 1)) * 4;
                    for (uint32_t b = 0; b < 4; b++) {
                        *dst++ = src[at + b];
                    }
                }
            }
            return;
        }
        const uint8_t* y = m_frames[index].data();
        const uint8_t* u = y + size_t(m_width) * m_height;
        const uint8_t* v = u + size_t(m_width / 2) * (m_height / 2);
        auto put = [&](uint8_t sample) {
            if (p010) {
                *dst++ = 0;
            }
            *dst++ = sample;
        };
        for (uint32_t row = 0; row < height; row++) {
            const uint8_t* src = y + size_t(std::min(row, m_height - 1)) * m_width;
            for (uint32_t col = 0; col < width; col++) {
                put(src[std::min(col, m_width - 1)]);
            }
        }
        const uint32_t chromaWidth = m_width / 2;
        const uint32_t chromaHeight = m_height / 2;
        for (uint32_t row = 0; row < height / 2; row++) {
            const size_t line = size_t(std::min(row, chromaHeight - 1)) * chromaWidth;
            for (uint32_t col = 0; col < width / 2; col++) {
                const uint32_t c = std::min(col, chromaWidth - 1);
                put(u[line + c]);
                put(v[line + c]);
            }
        }
    }

   private:
    uint32_t Variants(uint32_t fourcc) const { return ((fourcc == VA_FOURCC_P010) && !m_p010) ? 2 : 1; }

    // The VkVaTraceHash64 of the frame as the client's surface held it: a P010 source as it is; an
    // 8-bit source as NV12, or as P010 with the samples scaled to 10 bits as v << 2 (variant 0) or
    // (v << 2) | (v >> 6) (variant 1).
    uint64_t Hash(size_t index, uint32_t fourcc, uint32_t variant) const {
        uint64_t hash = kVkVaTraceHashSeed;
        if (m_p010) {
            if (fourcc != VA_FOURCC_P010) {
                return 0;
            }
            const size_t rowBytes = size_t(m_width) * 2;
            const uint8_t* data = m_frames[index].data();
            for (uint32_t r = 0; r < m_height + m_height / 2; r++) {
                hash = VkVaTraceHash64(hash, data + r * rowBytes, rowBytes);
            }
            return hash;
        }
        const uint8_t* y = m_frames[index].data();
        const uint8_t* u = y + size_t(m_width) * m_height;
        const uint8_t* v = u + size_t(m_width / 2) * (m_height / 2);
        const bool p010 = (fourcc == VA_FOURCC_P010);
        std::vector<uint8_t> row(size_t(m_width) * (p010 ? 2 : 1));
        auto sample = [&](uint8_t*& dst, uint8_t s) {
            if (p010) {
                const uint16_t ten = (variant == 0) ? uint16_t(s << 2) : uint16_t((s << 2) | (s >> 6));
                const uint16_t stored = uint16_t(ten << 6);
                *dst++ = uint8_t(stored & 0xff);
                *dst++ = uint8_t(stored >> 8);
            } else {
                *dst++ = s;
            }
        };
        for (uint32_t r = 0; r < m_height; r++) {
            uint8_t* dst = row.data();
            for (uint32_t c = 0; c < m_width; c++) {
                sample(dst, y[size_t(r) * m_width + c]);
            }
            hash = VkVaTraceHash64(hash, row.data(), row.size());
        }
        for (uint32_t r = 0; r < m_height / 2; r++) {
            uint8_t* dst = row.data();
            for (uint32_t c = 0; c < m_width / 2; c++) {
                sample(dst, u[size_t(r) * (m_width / 2) + c]);
                sample(dst, v[size_t(r) * (m_width / 2) + c]);
            }
            hash = VkVaTraceHash64(hash, row.data(), row.size());
        }
        return hash;
    }

    uint32_t m_width = 0;
    uint32_t m_height = 0;
    bool m_p010 = false;
    std::vector<std::vector<uint8_t>> m_frames;
    std::map<uint32_t, std::map<uint64_t, int32_t>> m_hashes;
};

// The stream: Annex B as the pictures come, or IVF with one frame per temporal unit.
class StreamWriter {
   public:
    ~StreamWriter() { Close(); }
    bool Open(const char* path, bool ivf, uint32_t width, uint32_t height) {
        m_file = fopen(path, "wb");
        m_ivf = ivf;
        if ((m_file != nullptr) && ivf) {
            uint8_t header[32] = {'D', 'K', 'I', 'F', 0, 0, 32, 0, 'A', 'V', '0', '1'};
            Put16(header + 12, width);
            Put16(header + 14, height);
            Put32(header + 16, 30);
            Put32(header + 20, 1);
            fwrite(header, 1, sizeof(header), m_file);
        }
        return m_file != nullptr;
    }
    void Write(const std::vector<uint8_t>& bytes) {
        if (m_ivf) {
            uint8_t header[12] = {};
            Put32(header, static_cast<uint32_t>(bytes.size()));
            Put32(header + 4, m_frames);
            fwrite(header, 1, sizeof(header), m_file);
        }
        fwrite(bytes.data(), 1, bytes.size(), m_file);
        m_frames++;
    }
    void Close() {
        if (m_file == nullptr) {
            return;
        }
        if (m_ivf) {
            uint8_t count[4] = {};
            Put32(count, m_frames);
            fseek(m_file, 24, SEEK_SET);
            fwrite(count, 1, sizeof(count), m_file);
        }
        fclose(m_file);
        m_file = nullptr;
    }

   private:
    static void Put16(uint8_t* p, uint32_t v) {
        p[0] = uint8_t(v);
        p[1] = uint8_t(v >> 8);
    }
    static void Put32(uint8_t* p, uint32_t v) {
        Put16(p, v);
        Put16(p + 2, v >> 16);
    }
    FILE* m_file = nullptr;
    bool m_ivf = false;
    uint32_t m_frames = 0;
};

struct Options {
    const char* capture = nullptr;
    const char* source = nullptr;
    const char* out = nullptr;
    const char* report = nullptr;
    uint32_t width = 0;
    uint32_t height = 0;
    int32_t deviceId = -1;
    uint32_t depth = 4;
    bool validate = false;
    bool p010 = false;
    bool faults = false;
};

bool ParseOptions(int argc, char** argv, Options* o) {
    for (int i = 1; i < argc; i++) {
        const bool more = (i + 1 < argc);
        if ((strcmp(argv[i], "--source") == 0) && more) {
            o->source = argv[++i];
        } else if ((strcmp(argv[i], "--out") == 0) && more) {
            o->out = argv[++i];
        } else if ((strcmp(argv[i], "--report") == 0) && more) {
            o->report = argv[++i];
        } else if ((strcmp(argv[i], "--size") == 0) && more) {
            if (sscanf(argv[++i], "%ux%u", &o->width, &o->height) != 2) {
                return false;
            }
        } else if ((strcmp(argv[i], "--device-id") == 0) && more) {
            o->deviceId = static_cast<int32_t>(strtol(argv[++i], nullptr, 0));
        } else if ((strcmp(argv[i], "--depth") == 0) && more) {
            o->depth = static_cast<uint32_t>(strtoul(argv[++i], nullptr, 0));
        } else if (strcmp(argv[i], "--validate") == 0) {
            o->validate = true;
        } else if (strcmp(argv[i], "--faults") == 0) {
            o->faults = true;
        } else if ((strcmp(argv[i], "--source-format") == 0) && more) {
            const char* format = argv[++i];
            if ((strcmp(format, "p010") != 0) && (strcmp(format, "yuv420p") != 0)) {
                return false;
            }
            o->p010 = (strcmp(format, "p010") == 0);
        } else if (argv[i][0] != '-') {
            o->capture = argv[i];
        } else {
            return false;
        }
    }
    return (o->capture != nullptr) && (o->source != nullptr) && ((o->out != nullptr) || o->faults) && (o->width >= 2) &&
           (o->height >= 2) && (o->depth >= 1) && (o->depth <= 8);
}

VkVideoCodecOperationFlagBitsKHR OperationOf(VkVaCaptureCodec codec) {
    switch (codec) {
        case VkVaCaptureCodec::H264:
            return VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR;
        case VkVaCaptureCodec::H265:
            return VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR;
        case VkVaCaptureCodec::AV1:
            return VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR;
        default:
            return VK_VIDEO_CODEC_OPERATION_NONE_KHR;
    }
}

// The codec of the capture's first encode context.
VkVaCaptureCodec CaptureCodec(const char* path, std::string* error) {
    VkVaTraceReader reader;
    if (!reader.Open(path, error)) {
        return VkVaCaptureCodec::Unset;
    }
    VkVaTraceRecord r;
    while (reader.Next(&r, error)) {
        if (r.kind == VkVaTraceKind::Context) {
            const VkVaCaptureCodec codec = VkVaCaptureCodecOf(r.profile, r.entrypoint);
            if (codec != VkVaCaptureCodec::Unset) {
                return codec;
            }
        }
    }
    if (error->empty()) {
        *error = std::string(path) + " has no encode context";
    }
    return VkVaCaptureCodec::Unset;
}

VkResult CreateDevice(VulkanDeviceContext* dev, VkVideoCodecOperationFlagBitsKHR operation, const Options& o) {
    // The extensions of the encode and of the codec's encode.
    static const char* const h264[] = {VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
                                       VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_H264_EXTENSION_NAME, nullptr};
    static const char* const h265[] = {VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
                                       VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_H265_EXTENSION_NAME, nullptr};
    static const char* const av1[] = {VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
                                      VK_KHR_VIDEO_ENCODE_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_ENCODE_AV1_EXTENSION_NAME, nullptr};
    static const char* const optional[] = {VK_KHR_VIDEO_MAINTENANCE_1_EXTENSION_NAME, nullptr};
    if (o.validate) {
        static const char* const layers[] = {"VK_LAYER_KHRONOS_validation", nullptr};
        static const char* const instanceExtensions[] = {VK_EXT_DEBUG_UTILS_EXTENSION_NAME, nullptr};
        dev->AddReqInstanceLayers(layers);
        dev->AddReqInstanceExtensions(instanceExtensions);
    }
    dev->AddReqDeviceExtensions((operation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR)   ? h264
                                : (operation == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) ? h265
                                                                                              : av1);
    dev->AddOptDeviceExtensions(optional);
    VkResult result = dev->InitVulkanDevice("vkva-encode-device", VK_NULL_HANDLE, false);
    if (result != VK_SUCCESS) {
        return result;
    }
    if (o.validate) {
        dev->InitDebugReport(true, false);
    }
    // The encode queue's family copies the inputs too.
    result = dev->InitPhysicalDevice(o.deviceId, vk::DeviceUuidUtils(), VK_QUEUE_VIDEO_ENCODE_BIT_KHR | VK_QUEUE_TRANSFER_BIT,
                                     nullptr, 0, VK_VIDEO_CODEC_OPERATION_NONE_KHR,
                                     VK_QUEUE_VIDEO_ENCODE_BIT_KHR | VK_QUEUE_TRANSFER_BIT, operation);
    if (result != VK_SUCCESS) {
        return result;
    }
    return dev->CreateVulkanDevice(0, 1, operation, false, false, false, false);
}

// Writes a frame into an input image on the encode queue and waits for it: the image is in
// TRANSFER_DST_OPTIMAL after it.
class Uploader {
   public:
    VkResult Configure(const VulkanDeviceContext* dev, VkFormat format, VkExtent2D extent) {
        m_dev = dev;
        m_format = format;
        m_extent = extent;
        m_bytesPerSample = (format == VK_FORMAT_G10X6_B10X6R10X6_2PLANE_420_UNORM_3PACK16) ? 2 : 1;
        const VkDeviceSize size = VkDeviceSize(extent.width) * extent.height * 3 / 2 * m_bytesPerSample;
        VkResult result =
            VkBufferResource::Create(dev, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, size, m_staging);
        if (result == VK_SUCCESS) {
            result = VulkanCommandBufferPool::Create(dev, m_pool);
        }
        if (result == VK_SUCCESS) {
            result =
                m_pool->Configure(dev, 1, static_cast<uint32_t>(dev->GetVideoEncodeQueueFamilyIdx()), false, nullptr, false, true);
        }
        return result;
    }

    VkResult Upload(const Source& source, size_t frame, VkImage image, uint32_t layer) {
        VkDeviceSize available = 0;
        uint8_t* data = m_staging->GetDataPtr(0, available);
        if (data == nullptr) {
            return VK_ERROR_MEMORY_MAP_FAILED;
        }
        source.Planes(frame, m_format, m_extent.width, m_extent.height, data);
        VkSharedBaseObj<VulkanCommandBufferPool::PoolNode> node;
        if (!m_pool->GetAvailablePoolNode(node)) {
            return VK_ERROR_TOO_MANY_OBJECTS;
        }
        const VkCommandBufferBeginInfo begin = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                                VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        const VkCommandBuffer cmd = node->BeginCommandBufferRecording(begin);
        VkImageMemoryBarrier2KHR barrier = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2_KHR};
        barrier.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT_KHR;
        barrier.srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT_KHR | VK_ACCESS_2_MEMORY_WRITE_BIT_KHR;
        barrier.dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT_KHR;
        barrier.dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT_KHR;
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
        VkDependencyInfoKHR dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO_KHR};
        dependency.imageMemoryBarrierCount = 1;
        dependency.pImageMemoryBarriers = &barrier;
        m_dev->CmdPipelineBarrier2KHR(cmd, &dependency);
        VkBufferImageCopy copies[2] = {};
        copies[0].bufferOffset = 0;
        copies[0].bufferRowLength = m_extent.width;
        copies[0].bufferImageHeight = m_extent.height;
        copies[0].imageSubresource = {VK_IMAGE_ASPECT_PLANE_0_BIT, 0, layer, 1};
        copies[0].imageExtent = {m_extent.width, m_extent.height, 1};
        copies[1].bufferOffset = VkDeviceSize(m_extent.width) * m_extent.height * m_bytesPerSample;
        copies[1].bufferRowLength = m_extent.width / 2;
        copies[1].bufferImageHeight = m_extent.height / 2;
        copies[1].imageSubresource = {VK_IMAGE_ASPECT_PLANE_1_BIT, 0, layer, 1};
        copies[1].imageExtent = {m_extent.width / 2, m_extent.height / 2, 1};
        m_dev->CmdCopyBufferToImage(cmd, m_staging->GetBuffer(), image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 2, copies);
        VkResult result = node->EndCommandBufferRecording(cmd);
        if (result != VK_SUCCESS) {
            return result;
        }
        VkCommandBufferSubmitInfoKHR commandInfo = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO_KHR};
        commandInfo.commandBuffer = cmd;
        VkSubmitInfo2KHR submit = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2_KHR};
        submit.commandBufferInfoCount = 1;
        submit.pCommandBufferInfos = &commandInfo;
        result = m_dev->MultiThreadedQueueSubmit(VulkanDeviceContext::ENCODE, 0, 1, &submit, node->GetFence(),
                                                 "vkva-encode-device upload");
        if (result != VK_SUCCESS) {
            node->ResetCommandBuffer(false);
            return result;
        }
        node->SetCommandBufferSubmitted();
        result = node->SyncHostOnCmdBuffComplete(true, "vkva-encode-device upload");
        node->ResetCommandBuffer(false);
        return result;
    }

   private:
    const VulkanDeviceContext* m_dev = nullptr;
    VkFormat m_format = VK_FORMAT_UNDEFINED;
    VkExtent2D m_extent = {};
    uint32_t m_bytesPerSample = 1;
    VkSharedBaseObj<VkBufferResource> m_staging;
    VkSharedBaseObj<VulkanCommandBufferPool> m_pool;
};

// A timeline semaphore of the tool's, which the encodes signal as their inputs' signal semaphore.
class InputTimeline {
   public:
    explicit InputTimeline(const VulkanDeviceContext* dev) : m_dev(dev) {}
    ~InputTimeline() {
        if (m_semaphore != VK_NULL_HANDLE) {
            m_dev->DestroySemaphore(*m_dev, m_semaphore, nullptr);
        }
    }
    InputTimeline(const InputTimeline&) = delete;
    InputTimeline& operator=(const InputTimeline&) = delete;

    VkResult Create() {
        VkSemaphoreTypeCreateInfo type = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
        type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
        const VkSemaphoreCreateInfo info = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type, 0};
        return m_dev->CreateSemaphore(*m_dev, &info, nullptr, &m_semaphore);
    }
    VkSemaphore Semaphore() const { return m_semaphore; }
    // Whether the semaphore reaches value within a second.
    bool Reached(uint64_t value) const {
        VkSemaphoreWaitInfo wait = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
        wait.semaphoreCount = 1;
        wait.pSemaphores = &m_semaphore;
        wait.pValues = &value;
        return m_dev->WaitSemaphores(*m_dev, &wait, 1000ull * 1000 * 1000) == VK_SUCCESS;
    }
    uint64_t Value() const {
        uint64_t value = 0;
        return (m_dev->GetSemaphoreCounterValue(*m_dev, m_semaphore, &value) == VK_SUCCESS) ? value : UINT64_MAX;
    }

   private:
    const VulkanDeviceContext* m_dev;
    VkSemaphore m_semaphore = VK_NULL_HANDLE;
};

// A submitted picture until its output is written.
struct Pending {
    uint64_t id = 0;
    uint32_t index = 0;
    int32_t frame = -1;
    // The value the encode signals the tool's timeline with.
    uint64_t signalValue = 0;
    VkSharedBaseObj<VulkanVideoImagePoolNode> input;
    // AV1: whether the frame is shown, and the reference frames it refreshes.
    bool shown = true;
    uint8_t refreshFrameFlags = 0;
};

// The frame header OBU of show_existing_frame for a frame in reference frame mapIndex, for a sequence
// without frame ids and decoder model (5.9.2): the two flags' bits and the trailing bits.
std::vector<uint8_t> ShowExistingFrame(uint32_t mapIndex) {
    const uint8_t obuFrameHeader = 3;
    return {static_cast<uint8_t>((obuFrameHeader << 3) | 0x02), 1, static_cast<uint8_t>(0x80 | ((mapIndex & 7) << 4) | 0x08)};
}

// The AV1 frames encoded hidden, until the stream shows them: by source frame, the reference frame
// that holds each.
class HiddenFrames {
   public:
    // After a picture's output: the show_existing_frame headers that are due.
    std::vector<std::vector<uint8_t>> After(const Pending& p) {
        std::vector<std::vector<uint8_t>> headers;
        if (!p.shown) {
            for (uint32_t i = 0; i < 8; i++) {
                if (p.refreshFrameFlags & (1u << i)) {
                    m_hidden[p.frame] = i;
                    break;
                }
            }
        } else {
            m_nextShown = std::max(m_nextShown, p.frame + 1);
        }
        for (auto it = m_hidden.find(m_nextShown); it != m_hidden.end(); it = m_hidden.find(m_nextShown)) {
            headers.push_back(ShowExistingFrame(it->second));
            m_hidden.erase(it);
            m_nextShown++;
        }
        return headers;
    }

   private:
    std::map<int32_t, uint32_t> m_hidden;
    int32_t m_nextShown = 0;
};

// ---- --faults: the encode context's refusals, and its device failures with the recovery after them ----

template <typename Pfn>
struct FaultHook;

// A fault in one entry point of the device context's dispatch table, through which the encode context
// calls the device: once armed, `after` calls pass through and the next returns `failure`, once. Each
// entry point's PFN type has its own hook.
template <typename... Args>
struct FaultHook<VkResult(VKAPI_PTR*)(Args...)> {
    static inline VkResult(VKAPI_PTR* real)(Args...) = nullptr;
    static inline int32_t countdown = -1;
    static inline VkResult failure = VK_SUCCESS;
    static inline uint32_t fired = 0;
    static VkResult VKAPI_CALL Call(Args... args) {
        if (countdown == 0) {
            countdown = -1;
            fired++;
            return failure;
        }
        if (countdown > 0) {
            countdown--;
        }
        return real(args...);
    }
};

template <typename Pfn>
void Arm(Pfn& slot, int32_t after, VkResult failure) {
    using Hook = FaultHook<Pfn>;
    if (slot != &Hook::Call) {
        Hook::real = slot;
        slot = &Hook::Call;
    }
    Hook::countdown = after;
    Hook::failure = failure;
    Hook::fired = 0;
}

// Restores the entry point; the number of calls that failed.
template <typename Pfn>
uint32_t Disarm(Pfn& slot) {
    using Hook = FaultHook<Pfn>;
    if (slot == &Hook::Call) {
        slot = Hook::real;
    }
    Hook::countdown = -1;
    return Hook::fired;
}

// A device whose answer is wrong in one way: these hooks call the device's entry point, then change
// what it wrote.
PFN_vkGetQueryPoolResults g_deviceQueryResults = nullptr;
PFN_vkGetPhysicalDeviceVideoCapabilitiesKHR g_deviceCapabilities = nullptr;

// Feedback that states more bytes written than any bitstream buffer holds.
VkResult VKAPI_CALL OverstatedQueryResults(VkDevice device, VkQueryPool pool, uint32_t first, uint32_t count, size_t size,
                                           void* data, VkDeviceSize stride, VkQueryResultFlags flags) {
    const VkResult result = g_deviceQueryResults(device, pool, first, count, size, data, stride, flags);
    if ((result == VK_SUCCESS) && (size >= 2 * sizeof(uint32_t))) {
        static_cast<uint32_t*>(data)[1] = UINT32_MAX;  // VK_VIDEO_ENCODE_FEEDBACK_BITSTREAM_BYTES_WRITTEN
    }
    return result;
}

// AV1 encode capabilities without frame size override.
VkResult VKAPI_CALL CapabilitiesWithoutFrameSizeOverride(VkPhysicalDevice physicalDevice, const VkVideoProfileInfoKHR* profile,
                                                         VkVideoCapabilitiesKHR* capabilities) {
    const VkResult result = g_deviceCapabilities(physicalDevice, profile, capabilities);
    for (auto* s = reinterpret_cast<VkBaseOutStructure*>(capabilities); s != nullptr; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR) {
            reinterpret_cast<VkVideoEncodeAV1CapabilitiesKHR*>(s)->flags &=
                ~VK_VIDEO_ENCODE_AV1_CAPABILITY_FRAME_SIZE_OVERRIDE_BIT_KHR;
        }
    }
    return result;
}

// Capabilities that state separate reference images: the DPB pool creates each slot's image when the
// context takes the slot.
VkResult VKAPI_CALL CapabilitiesWithSeparateReferenceImages(VkPhysicalDevice physicalDevice, const VkVideoProfileInfoKHR* profile,
                                                            VkVideoCapabilitiesKHR* capabilities) {
    const VkResult result = g_deviceCapabilities(physicalDevice, profile, capabilities);
    capabilities->flags |= VK_VIDEO_CAPABILITY_SEPARATE_REFERENCE_IMAGES_BIT_KHR;
    return result;
}

// A device with H.264 decode and no encode queue.
VkResult CreateDecodeOnlyDevice(VulkanDeviceContext* dev, const Options& o) {
    static const char* const extensions[] = {VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME, VK_KHR_VIDEO_QUEUE_EXTENSION_NAME,
                                             VK_KHR_VIDEO_DECODE_QUEUE_EXTENSION_NAME, VK_KHR_VIDEO_DECODE_H264_EXTENSION_NAME,
                                             nullptr};
    dev->AddReqDeviceExtensions(extensions);
    VkResult result = dev->InitVulkanDevice("vkva-encode-device decode", VK_NULL_HANDLE, false);
    if (result != VK_SUCCESS) {
        return result;
    }
    result = dev->InitPhysicalDevice(o.deviceId, vk::DeviceUuidUtils(), VK_QUEUE_VIDEO_DECODE_BIT_KHR, nullptr,
                                     VK_QUEUE_VIDEO_DECODE_BIT_KHR, VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, 0,
                                     VK_VIDEO_CODEC_OPERATION_NONE_KHR);
    if (result != VK_SUCCESS) {
        return result;
    }
    return dev->CreateVulkanDevice(1, 0, VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR, false, false, false, false);
}

// The size of a view's image.
VkExtent2D ExtentOf(const VkImageResourceView& view) {
    const VkExtent3D& extent = view.GetImageResource()->GetImageCreateInfo().extent;
    return {extent.width, extent.height};
}

// A picture the scenarios encode: one of the capture's first, translated, and the source frame its
// surface held.
struct FaultPicture {
    enc::EncodePacket packet;
    size_t frame = 0;
};

// The scenarios, each on a context of its own. A refusal leaves the context as it was; after a device
// failure the context starts a new session at the next picture, which the scenario encodes.
class FaultRunner {
   public:
    FaultRunner(VulkanDeviceContext* dev, const Source& source, std::vector<FaultPicture> pictures, const Options& o, FILE* report)
        : m_dev(dev), m_source(source), m_pictures(std::move(pictures)), m_options(o), m_report(report) {}

    VkResult Prepare() {
        const enc::EncodeFormat& format = m_pictures.front().packet.format;
        enc::EncodeConfiguration configuration;
        VkResult result = enc::CreateEncodeContext(m_dev, m_probe);
        if (result == VK_SUCCESS) {
            result = m_probe->Configure(format, &configuration);
        }
        if (result == VK_SUCCESS) {
            result = VulkanVideoImagePool::Create(m_dev, m_inputs);
        }
        if (result == VK_SUCCESS) {
            result = m_inputs->Configure(m_dev, kInputs, configuration.inputFormat, configuration.inputExtent,
                                         VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                         static_cast<uint32_t>(m_dev->GetVideoEncodeQueueFamilyIdx()),
                                         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, configuration.pProfile, VK_IMAGE_ASPECT_COLOR_BIT,
                                         false, false, false);
        }
        if (result == VK_SUCCESS) {
            result = m_uploader.Configure(m_dev, configuration.inputFormat, configuration.inputExtent);
        }
        return result;
    }

    // Every scenario; the number that failed.
    uint32_t Run() {
        ConfigureScenarios();
        RefusalScenarios();
        ParameterScenarios();
        DeviceFailureScenarios();
        FeedbackScenarios();
        SignalScenarios();
        HolderScenarios();
        RateScenarios();
        CreateScenarios();
        return m_failures;
    }

   private:
    // Input images for every picture the scenarios keep in flight, and two more.
    static constexpr uint32_t kInputs = 12;

    void Check(bool ok, const std::string& what) {
        fprintf(stdout, "%s %s\n", ok ? "PASS" : "FAIL", what.c_str());
        if (m_report) {
            fprintf(m_report, "%s\t%s\n", ok ? "PASS" : "FAIL", what.c_str());
        }
        m_failures += ok ? 0 : 1;
    }

    VkSharedBaseObj<enc::IEncodeContext> NewContext() {
        m_held.clear();
        VkSharedBaseObj<enc::IEncodeContext> context;
        enc::CreateEncodeContext(m_dev, context);
        return context;
    }

    const enc::EncodePacket& Packet(size_t index) const { return m_pictures[index].packet; }

    // Picture index's source frame in a free input image.
    VkResult Input(size_t index, enc::EncodeInputPicture* input) {
        VkSharedBaseObj<VulkanVideoImagePoolNode> node;
        if (!m_inputs->GetAvailableImage(node, VK_IMAGE_LAYOUT_UNDEFINED)) {
            return VK_ERROR_TOO_MANY_OBJECTS;
        }
        VkSharedBaseObj<VkImageResourceView> view;
        node->GetImageView(view);
        const VkImage image = view->GetImageResource()->GetImage();
        const uint32_t layer = view->GetImageSubresourceRange().baseArrayLayer;
        const VkResult result = m_uploader.Upload(m_source, m_pictures[index].frame, image, layer);
        if (result != VK_SUCCESS) {
            return result;
        }
        input->image = image;
        input->view = view->GetImageView();
        input->extent = ExtentOf(*view);
        input->baseArrayLayer = layer;
        input->layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        m_held.push_back(node);
        return VK_SUCCESS;
    }

    // Submits packet with picture index's source frame.
    VkResult Submit(VkSharedBaseObj<enc::IEncodeContext>& context, const enc::EncodePacket& packet, size_t index, uint64_t* id) {
        enc::EncodeInputPicture input;
        VkResult result = Input(index, &input);
        if (result != VK_SUCCESS) {
            return result;
        }
        enc::EncodeSubmission submission;
        result = context->SubmitPicture(packet, input, &submission);
        *id = submission.pictureId;
        return result;
    }

    // Submits packet and reads its output: true when the picture is coded; why not on stderr.
    bool Encode(VkSharedBaseObj<enc::IEncodeContext>& context, const enc::EncodePacket& packet, size_t index) {
        uint64_t id = 0;
        const VkResult submitted = Submit(context, packet, index, &id);
        if (submitted != VK_SUCCESS) {
            fprintf(stderr, "picture %zu: SubmitPicture: VkResult %d\n", index, submitted);
            return false;
        }
        enc::EncodeFeedback feedback;
        const VkResult result = context->GetFeedback(id, UINT64_MAX, &feedback);
        // The picture is complete: its input image is free again.
        m_held.pop_back();
        if ((result != VK_SUCCESS) || (feedback.status != VK_QUERY_RESULT_STATUS_COMPLETE_KHR) || (feedback.codedBytes == 0)) {
            fprintf(stderr, "picture %zu: GetFeedback: VkResult %d, status %d, %u bytes\n", index, result, feedback.status,
                    feedback.codedBytes);
            return false;
        }
        return true;
    }

    // A copy of the packet with parameter sets edit changes, under a new identity.
    template <typename Edit>
    static enc::EncodePacket WithSets(enc::EncodePacket packet, uint64_t identity, Edit edit) {
        auto sets = std::make_shared<enc::EncodeParameterSets>(*packet.parameterSets);
        sets->identity = identity;
        edit(*sets);
        packet.parameterSets = sets;
        return packet;
    }

    // The first picture after the first that uses two reference-state entries; 0 for none.
    size_t TwoReferencePicture() const {
        for (size_t i = 1; i < m_pictures.size(); i++) {
            const enc::EncodePacket& p = m_pictures[i].packet;
            bool used[enc::MaxReferenceEntries] = {};
            auto use = [&](uint8_t entry) {
                if (entry < p.referenceCount) {
                    used[entry] = true;
                }
            };
            if (p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {
                for (uint8_t name : p.av1.referenceNames) {
                    use(name);
                }
            } else {
                const uint8_t* l0 =
                    (p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) ? p.h264.lists.RefPicList0 : p.h265.lists.RefPicList0;
                const uint8_t* l1 =
                    (p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) ? p.h264.lists.RefPicList1 : p.h265.lists.RefPicList1;
                for (uint32_t k = 0; k < 2; k++) {
                    use(l0[k]);
                    use(l1[k]);
                }
            }
            if (std::count(std::begin(used), std::end(used), true) >= 2) {
                return i;
            }
        }
        return 0;
    }

    // Configure: the formats the context or the device does not encode, then the device's failures
    // while the context configures; each time the context configures after it.
    void ConfigureScenarios() {
        const enc::EncodeFormat format = Packet(0).format;
        enc::EncodeConfiguration configuration;
        auto refused = [&](const std::string& what, const enc::EncodeFormat& f, VkResult expected) {
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            const VkResult result = context->Configure(f, &configuration);
            Check(result == expected, "configure: " + what + " is refused (" + std::to_string(result) + ")");
            Check(context->Configure(format, &configuration) == VK_SUCCESS, "configure: then the capture's format");
        };
        enc::EncodeFormat f = format;
        f.codec = VK_VIDEO_CODEC_OPERATION_DECODE_H264_BIT_KHR;
        refused("a decode operation", f, VK_ERROR_VIDEO_PROFILE_CODEC_NOT_SUPPORTED_KHR);
        f = format;
        f.chromaSubsampling = VK_VIDEO_CHROMA_SUBSAMPLING_MONOCHROME_BIT_KHR;
        refused("monochrome", f, VK_ERROR_FORMAT_NOT_SUPPORTED);
        f = format;
        f.bitDepth = VK_VIDEO_COMPONENT_BIT_DEPTH_12_BIT_KHR;
        refused("12-bit", f, VK_ERROR_FORMAT_NOT_SUPPORTED);
        f = format;
        f.codedExtent = {65520, 16};
        refused("a picture wider than the device codes", f, VK_ERROR_FORMAT_NOT_SUPPORTED);
        f = format;
        f.dpbSlotCount = 0;
        refused("no DPB slot", f, VK_ERROR_FORMAT_NOT_SUPPORTED);

        auto failing = [&](const std::string& what, auto& slot, int32_t after, VkResult failure, bool exact) {
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            Arm(slot, after, failure);
            const VkResult result = context->Configure(format, &configuration);
            const uint32_t fired = Disarm(slot);
            Check((fired == 1) && (exact ? (result == failure) : (result != VK_SUCCESS)),
                  "configure: " + what + " fails it (" + std::to_string(result) + ")");
            Check(context->Configure(format, &configuration) == VK_SUCCESS, "configure: then again, " + what);
        };
        VulkanDeviceContext& dev = *m_dev;
        failing("the capability query", dev.GetPhysicalDeviceVideoCapabilitiesKHR, 0, VK_ERROR_OUT_OF_HOST_MEMORY, true);
        failing("the format count query", dev.GetPhysicalDeviceVideoFormatPropertiesKHR, 0, VK_ERROR_OUT_OF_HOST_MEMORY, false);
        failing("the format list query", dev.GetPhysicalDeviceVideoFormatPropertiesKHR, 1, VK_ERROR_OUT_OF_HOST_MEMORY, false);
        failing("the video session", dev.CreateVideoSessionKHR, 0, VK_ERROR_OUT_OF_DEVICE_MEMORY, true);
        failing("a DPB image", dev.CreateImage, 0, VK_ERROR_OUT_OF_DEVICE_MEMORY, false);
        failing("a DPB slot's image view", dev.CreateImageView, 0, VK_ERROR_OUT_OF_HOST_MEMORY, false);
        {
            // Separate reference images: the second slot's image fails as the context takes the slot.
            // Configure stops before any coding command.
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            g_deviceCapabilities = dev.GetPhysicalDeviceVideoCapabilitiesKHR;
            dev.GetPhysicalDeviceVideoCapabilitiesKHR = CapabilitiesWithSeparateReferenceImages;
            Arm(dev.CreateImage, 1, VK_ERROR_OUT_OF_DEVICE_MEMORY);
            const VkResult result = context->Configure(format, &configuration);
            const uint32_t fired = Disarm(dev.CreateImage);
            dev.GetPhysicalDeviceVideoCapabilitiesKHR = g_deviceCapabilities;
            Check((fired == 1) && (result == VK_ERROR_OUT_OF_DEVICE_MEMORY) && (format.dpbSlotCount > 1),
                  "configure: a DPB slot's own image fails it (" + std::to_string(result) + ")");
            Check(context->Configure(format, &configuration) == VK_SUCCESS, "configure: then again, a DPB slot's own image");
        }
        failing("the feedback query pool", dev.CreateQueryPool, 0, VK_ERROR_OUT_OF_DEVICE_MEMORY, true);

        VulkanDeviceContext decodeOnly;
        if (CreateDecodeOnlyDevice(&decodeOnly, m_options) == VK_SUCCESS) {
            VkSharedBaseObj<enc::IEncodeContext> context;
            enc::CreateEncodeContext(&decodeOnly, context);
            Check(context && (context->Configure(format, &configuration) == VK_ERROR_FEATURE_NOT_PRESENT),
                  "configure: a device without an encode queue");
        } else {
            Check(false, "configure: a device without an encode queue (no H.264 decode device)");
        }
    }

    // SubmitPicture: packets the translators never give.
    void RefusalScenarios() {
        const enc::EncodePacket& first = Packet(0);
        const VkVideoCodecOperationFlagBitsKHR codec = first.codec;
        VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
        Check(Encode(context, first, 0), "refusals: the first picture");
        uint64_t id = 0;
        enc::EncodePacket p = first;
        p.referenceCount = enc::MaxReferenceEntries + 1;
        Check(Submit(context, p, 0, &id) == VK_ERROR_VALIDATION_FAILED, "refusals: 17 reference-state entries");
        p = first;
        p.parameterSets = nullptr;
        Check(Submit(context, p, 0, &id) == VK_ERROR_VALIDATION_FAILED, "refusals: no parameter sets");
        // A picture cropped to nothing.
        if (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) {
            p = WithSets(first, 0x1111, [](enc::EncodeParameterSets& s) {
                s.h264.sps.flags.frame_cropping_flag = 1;
                s.h264.sps.frame_crop_right_offset = 10000;
            });
        } else if (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
            p = WithSets(first, 0x1111, [](enc::EncodeParameterSets& s) {
                s.h265.sps.flags.conformance_window_flag = 1;
                s.h265.sps.conf_win_bottom_offset = 10000;
            });
        } else {
            p = first;
            p.av1.frameExtent = {0, 0};
        }
        Check(Submit(context, p, 0, &id) == VK_ERROR_FORMAT_NOT_SUPPORTED, "refusals: a picture cropped to nothing");
        for (const bool width : {true, false}) {
            enc::EncodeInputPicture input;
            const VkResult ready = Input(0, &input);
            (width ? input.extent.width : input.extent.height) = 64;
            enc::EncodeSubmission submission;
            Check((ready == VK_SUCCESS) && (context->SubmitPicture(first, input, &submission) == VK_ERROR_FORMAT_NOT_SUPPORTED),
                  std::string("refusals: an input image of less ") + (width ? "width" : "height") + " than the picture");
        }
        if (m_pictures.size() > 1) {
            Check(Encode(context, Packet(1), 1), "refusals: then the second picture, from the first");
        }
        if (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) {
            // A conformance window that crops 8 samples each way: coded, at the smaller size.
            p = WithSets(first, 0x2222, [](enc::EncodeParameterSets& s) {
                s.h265.sps.flags.conformance_window_flag = 1;
                s.h265.sps.conf_win_right_offset = 4;
                s.h265.sps.conf_win_bottom_offset = 4;
            });
            Check(Encode(context, p, 0), "refusals: an H.265 conformance window is coded");
        }
        if (codec == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR) {
            // A frame smaller than the session, which a device without frame size override refuses.
            p = first;
            p.av1.frameExtent.width -= 64;
            const VkResult result = Submit(context, p, 0, &id);
            Check((result == VK_SUCCESS) || (result == VK_ERROR_FORMAT_NOT_SUPPORTED),
                  "refusals: a smaller AV1 frame (" + std::to_string(result) + ")");
            if (result == VK_SUCCESS) {
                enc::EncodeFeedback feedback;
                context->GetFeedback(id, UINT64_MAX, &feedback);
            }
            {
                // The same on a device without frame size override: refused.
                VkSharedBaseObj<enc::IEncodeContext> narrow = NewContext();
                g_deviceCapabilities = m_dev->GetPhysicalDeviceVideoCapabilitiesKHR;
                m_dev->GetPhysicalDeviceVideoCapabilitiesKHR = CapabilitiesWithoutFrameSizeOverride;
                enc::EncodeConfiguration configuration;
                const VkResult configured = narrow->Configure(first.format, &configuration);
                m_dev->GetPhysicalDeviceVideoCapabilitiesKHR = g_deviceCapabilities;
                Check((configured == VK_SUCCESS) && (Submit(narrow, p, 0, &id) == VK_ERROR_FORMAT_NOT_SUPPORTED),
                      "refusals: a smaller AV1 frame without frame size override");
            }
            if (m_pictures.size() > 1) {
                // The primary reference frame holds no entry of the reference state.
                p = Packet(1);
                p.av1.info.primary_ref_frame = 0;
                p.av1.referenceNames[0] = enc::NoEntry;
                p.av1.info.ref_frame_idx[0] = 0;
                p.av1.referenceFrames[0] = static_cast<uint8_t>(p.referenceCount + 1);
                Check(Submit(context, p, 1, &id) == VK_ERROR_VALIDATION_FAILED,
                      "refusals: an AV1 primary reference frame with no picture");
            }
        } else {
            // A parameter sets unit that writes no set.
            p = first;
            enc::EncodeUnit nothing;
            nothing.kind = enc::EncodeUnit::Kind::ParameterSets;
            p.prefix = {nothing};
            Check(Submit(context, p, 0, &id) == VK_ERROR_VALIDATION_FAILED, "refusals: a parameter sets unit of no set");
        }
        const size_t two = TwoReferencePicture();
        if (two != 0) {
            p = Packet(two);
            p.format.maxActiveReferences = 1;
            Check(Submit(context, p, two, &id) == VK_ERROR_FORMAT_NOT_SUPPORTED, "refusals: two references in a session of one");
        }
        if (m_pictures.size() > 1) {
            // A picture of a larger format with too small an input: refused before the context configures for the format, so
            // the session and the second picture's reference stay.
            VkSharedBaseObj<enc::IEncodeContext> kept = NewContext();
            const bool coded = Encode(kept, first, 0);
            p = first;
            p.format.codedExtent = {first.format.codedExtent.width + 64, first.format.codedExtent.height + 64};
            enc::EncodeInputPicture input;
            const VkResult ready = Input(0, &input);
            input.extent = {64, 64};
            enc::EncodeSubmission submission;
            Check(coded && (ready == VK_SUCCESS) && (kept->SubmitPicture(p, input, &submission) == VK_ERROR_FORMAT_NOT_SUPPORTED),
                  "refusals: a larger format with an input smaller than the picture");
            Check(Encode(kept, Packet(1), 1), "refusals: then the second picture of the format before, from the first");
        }
        // A picture whose reference the session never coded: a new session after the refusal above, or
        // the first picture's references absent.
        VkSharedBaseObj<enc::IEncodeContext> fresh = NewContext();
        if (m_pictures.size() > 1) {
            Check(Submit(fresh, Packet(1), 1, &id) != VK_SUCCESS, "refusals: a reference the session never coded");
            Check(Encode(fresh, first, 0), "refusals: then the first picture");
        }
    }

    // The session parameters objects: the device's failures, and more objects than the context keeps.
    void ParameterScenarios() {
        const enc::EncodePacket& first = Packet(0);
        VulkanDeviceContext& dev = *m_dev;
        uint64_t id = 0;
        {
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            Arm(dev.CreateVideoSessionParametersKHR, 0, VK_ERROR_OUT_OF_HOST_MEMORY);
            const VkResult result = Submit(context, first, 0, &id);
            Check((Disarm(dev.CreateVideoSessionParametersKHR) == 1) && (result == VK_ERROR_OUT_OF_HOST_MEMORY),
                  "parameters: their creation fails");
            Check(Encode(context, first, 0), "parameters: then the first picture");
        }
        const bool sets = std::any_of(first.prefix.begin(), first.prefix.end(),
                                      [](const enc::EncodeUnit& u) { return u.kind == enc::EncodeUnit::Kind::ParameterSets; });
        for (int32_t after = 0; sets && (after < 2); after++) {
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            Arm(dev.GetEncodedVideoSessionParametersKHR, after, VK_ERROR_OUT_OF_HOST_MEMORY);
            const VkResult result = Submit(context, first, 0, &id);
            Check((Disarm(dev.GetEncodedVideoSessionParametersKHR) == 1) && (result == VK_ERROR_OUT_OF_HOST_MEMORY),
                  std::string("parameters: the encoded parameter sets' ") + (after ? "bytes" : "size") + " query fails");
            Check(Encode(context, first, 0), "parameters: then the first picture");
        }
        {
            // Seventeen parameter sets: the context drops its sixteen objects for the seventeenth.
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            uint64_t coded = 0;
            while (
                (coded < 17) &&
                Encode(context, WithSets(first, first.parameterSets->identity + coded + 1, [](enc::EncodeParameterSets&) {}), 0)) {
                coded++;
            }
            Check(coded == 17, "parameters: seventeen parameter sets in one session (" + std::to_string(coded) + " coded)");
        }
    }

    // The device's failures while a picture is recorded and submitted: the context starts a new session
    // at the next picture.
    void DeviceFailureScenarios() {
        const enc::EncodePacket& first = Packet(0);
        VulkanDeviceContext& dev = *m_dev;
        uint64_t id = 0;
        {
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            enc::EncodeConfiguration configuration;
            context->Configure(first.format, &configuration);
            Arm(dev.CreateBuffer, 0, VK_ERROR_OUT_OF_DEVICE_MEMORY);
            const VkResult result = Submit(context, first, 0, &id);
            Check((Disarm(dev.CreateBuffer) == 1) && (result != VK_SUCCESS), "device: the bitstream buffer fails");
            Check(Encode(context, first, 0), "device: then the first picture");
        }
        auto failing = [&](const std::string& what, auto& slot, VkResult failure) {
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            Check(Encode(context, first, 0), "device: the first picture before " + what);
            enc::EncodeInputPicture input;
            if (Input(0, &input) != VK_SUCCESS) {
                Check(false, "device: an input for " + what);
                return;
            }
            enc::EncodeSubmission submission;
            Arm(slot, 0, failure);
            const VkResult result = context->SubmitPicture(first, input, &submission);
            const uint32_t fired = Disarm(slot);
            Check((fired == 1) && (result != VK_SUCCESS), "device: " + what + " fails (" + std::to_string(result) + ")");
            Check(Encode(context, first, 0), "device: a new session after " + what);
        };
        failing("the end of recording", dev.EndCommandBuffer, VK_ERROR_OUT_OF_HOST_MEMORY);
        failing("the submission", dev.QueueSubmit2KHR, VK_ERROR_DEVICE_LOST);
    }

    // GetFeedback: the device's failures and timeouts, unknown pictures, pictures in flight.
    void FeedbackScenarios() {
        const enc::EncodePacket& first = Packet(0);
        VulkanDeviceContext& dev = *m_dev;
        uint64_t id = 0;
        enc::EncodeFeedback feedback;
        auto lost = [&](const std::string& what, auto& slot) {
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            if (Submit(context, first, 0, &id) != VK_SUCCESS) {
                Check(false, "feedback: a picture for " + what);
                return;
            }
            // The device finishes the picture: only the reading of its output fails.
            dev.DeviceWaitIdle();
            Arm(slot, 0, VK_ERROR_DEVICE_LOST);
            const VkResult result = context->GetFeedback(id, UINT64_MAX, &feedback);
            Check((Disarm(slot) == 1) && (result == VK_ERROR_DEVICE_LOST) && (feedback.status == VK_QUERY_RESULT_STATUS_ERROR_KHR),
                  "feedback: " + what + " fails");
        };
        lost("the fence wait", dev.WaitForFences);
        lost("the feedback query", dev.GetQueryPoolResults);
        {
            // Feedback that states more bytes than the bitstream buffer holds: not a coded picture.
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            const bool submitted = (Submit(context, first, 0, &id) == VK_SUCCESS);
            g_deviceQueryResults = dev.GetQueryPoolResults;
            dev.GetQueryPoolResults = OverstatedQueryResults;
            const VkResult result = context->GetFeedback(id, UINT64_MAX, &feedback);
            dev.GetQueryPoolResults = g_deviceQueryResults;
            Check(submitted && (result == VK_SUCCESS) && (feedback.status == VK_QUERY_RESULT_STATUS_ERROR_KHR) &&
                      feedback.bytes.empty(),
                  "feedback: more bytes written than the buffer holds");
        }
        {
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            Check(context->GetFeedback(0x7fffffff, 0, &feedback) == VK_ERROR_UNKNOWN, "feedback: an unknown picture");
            uint64_t ids[3] = {};
            Check((Submit(context, first, 0, &ids[0]) == VK_SUCCESS) && (Submit(context, first, 0, &ids[1]) == VK_SUCCESS),
                  "feedback: two pictures in flight");
            // The earlier picture is not complete yet: neither is the later one's feedback.
            Arm(dev.WaitForFences, 0, VK_TIMEOUT);
            const VkResult earlier = context->GetFeedback(ids[1], 0, &feedback);
            Check((Disarm(dev.WaitForFences) == 1) && (earlier == VK_TIMEOUT), "feedback: the earlier picture times out");
            Check((context->GetFeedback(ids[1], UINT64_MAX, &feedback) == VK_SUCCESS) &&
                      (context->GetFeedback(ids[0], UINT64_MAX, &feedback) == VK_SUCCESS) &&
                      (feedback.status == VK_QUERY_RESULT_STATUS_COMPLETE_KHR),
                  "feedback: the later picture, then the earlier one its wait completed");
            Check(Submit(context, first, 0, &ids[2]) == VK_SUCCESS, "feedback: a third picture");
            Arm(dev.WaitForFences, 0, VK_TIMEOUT);
            const VkResult own = context->GetFeedback(ids[2], 0, &feedback);
            Check((Disarm(dev.WaitForFences) == 1) && (own == VK_TIMEOUT), "feedback: the picture itself times out");
            Check(context->GetFeedback(ids[2], UINT64_MAX, &feedback) == VK_SUCCESS, "feedback: then completes");
        }
        {
            // Nine pictures in flight: the ninth waits for the first.
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            std::vector<uint64_t> ids;
            bool submitted = true;
            for (size_t i = 0; i < 9; i++) {
                submitted = submitted && (Submit(context, first, 0, &id) == VK_SUCCESS);
                ids.push_back(id);
            }
            bool complete = submitted;
            for (uint64_t pictureId : ids) {
                complete = complete && (context->GetFeedback(pictureId, UINT64_MAX, &feedback) == VK_SUCCESS) &&
                           (feedback.status == VK_QUERY_RESULT_STATUS_COMPLETE_KHR);
            }
            Check(complete, "feedback: nine pictures in flight");
        }
        {
            // The wait for the first of eight fails: the ninth is refused. The upload waits on its own
            // fence, so the fault comes after it.
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            bool submitted = true;
            for (size_t i = 0; i < 8; i++) {
                submitted = submitted && (Submit(context, first, 0, &id) == VK_SUCCESS);
            }
            enc::EncodeInputPicture input;
            submitted = submitted && (Input(0, &input) == VK_SUCCESS);
            dev.DeviceWaitIdle();
            enc::EncodeSubmission submission;
            Arm(dev.WaitForFences, 0, VK_ERROR_DEVICE_LOST);
            const VkResult ninth = context->SubmitPicture(first, input, &submission);
            Check(submitted && (Disarm(dev.WaitForFences) == 1) && (ninth == VK_ERROR_DEVICE_LOST),
                  "feedback: the wait for a command buffer fails");
        }
        {
            // A new format while two pictures are in flight, the wait for the first failing: the
            // context configures.
            VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
            const bool submitted = (Submit(context, first, 0, &id) == VK_SUCCESS) && (Submit(context, first, 0, &id) == VK_SUCCESS);
            dev.DeviceWaitIdle();
            enc::EncodeFormat other = first.format;
            other.dpbSlotCount = (other.dpbSlotCount > 1) ? other.dpbSlotCount - 1 : other.dpbSlotCount + 1;
            enc::EncodeConfiguration configuration;
            Arm(dev.WaitForFences, 0, VK_ERROR_DEVICE_LOST);
            const VkResult result = context->Configure(other, &configuration);
            Check(submitted && (Disarm(dev.WaitForFences) == 1) && (result == VK_SUCCESS),
                  "feedback: a new format while a picture's wait fails");
        }
    }

    // Rate control the translators never send: QP bounds the wrong way round, a reset alone.
    void RateScenarios() {
        enc::EncodePacket p = Packet(0);
        VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
        const bool av1 = (p.codec == VK_VIDEO_CODEC_OPERATION_ENCODE_AV1_BIT_KHR);
        p.rateControl.control |= VK_VIDEO_CODING_CONTROL_ENCODE_RATE_CONTROL_BIT_KHR;
        p.rateControl.mode = VK_VIDEO_ENCODE_RATE_CONTROL_MODE_VBR_BIT_KHR;
        p.rateControl.averageBitrate = 1000000;
        p.rateControl.maxBitrate = 2000000;
        p.rateControl.frameRateNumerator = 30;
        p.rateControl.frameRateDenominator = 1;
        p.rateControl.virtualBufferSizeInMs = 1000;
        p.rateControl.initialVirtualBufferSizeInMs = 500;
        p.rateControl.useMinQp = true;
        p.rateControl.useMaxQp = true;
        p.rateControl.minQp = av1 ? 200 : 45;
        p.rateControl.maxQp = av1 ? 100 : 30;
        p.rateControl.fillerData = false;
        Check(Encode(context, p, 0), "rate: a minimum QP above the maximum");
        p = Packet(0);
        p.rateControl.control = VK_VIDEO_CODING_CONTROL_RESET_BIT_KHR;
        Check(Encode(context, p, 0), "rate: a reset without rate control");
    }

    // The input's signal semaphore: the encode of a picture signals its value, a refused picture
    // leaves it.
    void SignalScenarios() {
        const enc::EncodePacket& first = Packet(0);
        // Before the context, whose destruction waits for its pictures: the semaphore outlives their signals.
        InputTimeline timeline(m_dev);
        VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
        enc::EncodeInputPicture input;
        if ((timeline.Create() != VK_SUCCESS) || (Input(0, &input) != VK_SUCCESS)) {
            Check(false, "signal: a timeline semaphore and an input");
            return;
        }
        input.signalSemaphore = timeline.Semaphore();
        input.signalValue = 5;
        enc::EncodeSubmission submission;
        enc::EncodeFeedback feedback;
        const bool coded = (context->SubmitPicture(first, input, &submission) == VK_SUCCESS) &&
                           (context->GetFeedback(submission.pictureId, UINT64_MAX, &feedback) == VK_SUCCESS) &&
                           (feedback.status == VK_QUERY_RESULT_STATUS_COMPLETE_KHR);
        Check(coded && timeline.Reached(5) && (timeline.Value() == 5), "signal: the encode signals the input's semaphore");
        enc::EncodePacket refused = first;
        refused.referenceCount = enc::MaxReferenceEntries + 1;
        input.signalValue = 6;
        Check((context->SubmitPicture(refused, input, &submission) == VK_ERROR_VALIDATION_FAILED) && (timeline.Value() == 5),
              "signal: a refused picture leaves the input's semaphore");
    }

    // The input's holder: the context keeps it from the submission until the encode completes, at
    // GetFeedback or at its destruction, and keeps none for a refused picture.
    void HolderScenarios() {
        const enc::EncodePacket& first = Packet(0);
        VkSharedBaseObj<enc::IEncodeContext> context = NewContext();
        enc::EncodeInputPicture input;
        if (Input(0, &input) != VK_SUCCESS) {
            Check(false, "holder: an input");
            return;
        }
        std::weak_ptr<const void> watch;
        auto hold = [&]() {
            std::shared_ptr<const void> holder = std::make_shared<int>(0);
            watch = holder;
            input.holder = std::move(holder);
        };
        enc::EncodeSubmission submission;
        enc::EncodeFeedback feedback;
        hold();
        bool submitted = context->SubmitPicture(first, input, &submission) == VK_SUCCESS;
        input.holder.reset();
        bool held = !watch.expired();
        const bool coded = submitted && (context->GetFeedback(submission.pictureId, UINT64_MAX, &feedback) == VK_SUCCESS);
        Check(submitted && held && coded && watch.expired(), "holder: kept until the encode completes");
        // The encode leaves its input in the encode's layout, where the next picture of the input starts.
        input.layout = VK_IMAGE_LAYOUT_VIDEO_ENCODE_SRC_KHR;
        enc::EncodePacket refused = first;
        refused.referenceCount = enc::MaxReferenceEntries + 1;
        hold();
        const bool refusal = context->SubmitPicture(refused, input, &submission) == VK_ERROR_VALIDATION_FAILED;
        input.holder.reset();
        Check(refusal && watch.expired(), "holder: none kept for a refused picture");
        hold();
        submitted = context->SubmitPicture(first, input, &submission) == VK_SUCCESS;
        input.holder.reset();
        held = !watch.expired();
        context.reset();
        Check(submitted && held && watch.expired(), "holder: released by a context destroyed with the encode in flight");
    }

    void CreateScenarios() {
        VkSharedBaseObj<enc::IEncodeContext> context;
        Check(enc::CreateEncodeContext(nullptr, context) == VK_ERROR_INITIALIZATION_FAILED, "create: no device");
        Arm(m_dev->CreateSemaphore, 0, VK_ERROR_OUT_OF_HOST_MEMORY);
        const VkResult result = enc::CreateEncodeContext(m_dev, context);
        Check((Disarm(m_dev->CreateSemaphore) == 1) && (result == VK_ERROR_OUT_OF_HOST_MEMORY),
              "create: the timeline semaphore fails");
    }

    VulkanDeviceContext* m_dev;
    const Source& m_source;
    std::vector<FaultPicture> m_pictures;
    const Options& m_options;
    FILE* m_report;
    uint32_t m_failures = 0;
    VkSharedBaseObj<enc::IEncodeContext> m_probe;
    VkSharedBaseObj<VulkanVideoImagePool> m_inputs;
    Uploader m_uploader;
    std::vector<VkSharedBaseObj<VulkanVideoImagePoolNode>> m_held;
};

}  // namespace

int main(int argc, char** argv) {
    Options o;
    if (!ParseOptions(argc, argv, &o)) {
        fprintf(stderr,
                "usage: %s <capture> --source <file> --size WxH --out <stream> [--source-format yuv420p|p010] [--device-id 0xNNNN] "
                "[--depth 1-8] [--validate] "
                "[--report <file>]\n"
                "       %s <capture> --source <file> --size WxH --faults [--source-format yuv420p|p010] [--device-id 0xNNNN] "
                "[--validate] [--report <file>]\n",
                argv[0], argv[0]);
        return 2;
    }
    std::string error;
    Source source;
    if (!source.Open(o.source, o.width, o.height, o.p010, &error)) {
        fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    const VkVaCaptureCodec codec = CaptureCodec(o.capture, &error);
    if (codec == VkVaCaptureCodec::Unset) {
        fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    const VkVideoCodecOperationFlagBitsKHR operation = OperationOf(codec);

    VulkanDeviceContext dev;
    VkResult result = CreateDevice(&dev, operation, o);
    if (result != VK_SUCCESS) {
        fprintf(stderr, "no device with %s encode and transfers on its encode queue (VkResult %d)\n",
                (codec == VkVaCaptureCodec::H264)   ? "H.264"
                : (codec == VkVaCaptureCodec::H265) ? "H.265"
                                                    : "AV1",
                result);
        return 1;
    }
    VkPhysicalDeviceProperties properties = {};
    dev.GetPhysicalDeviceProperties(dev.getPhysicalDevice(), &properties);
    fprintf(stderr, "device %s (0x%04x), encode family %d\n", properties.deviceName, properties.deviceID,
            dev.GetVideoEncodeQueueFamilyIdx());
    // The timeline the encodes signal, with the value of the last picture submitted.
    InputTimeline signals(&dev);
    result = signals.Create();
    if (result != VK_SUCCESS) {
        fprintf(stderr, "the inputs' timeline semaphore: VkResult %d\n", result);
        return 1;
    }
    uint64_t signaled = 0;

    FILE* report = o.report ? fopen(o.report, "w") : nullptr;
    if (o.report && !report) {
        fprintf(stderr, "cannot write %s\n", o.report);
        return 1;
    }
    StreamWriter stream;
    bool streamOpen = false;

    VkVaTraceReader reader;
    if (!reader.Open(o.capture, &error)) {
        fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }
    std::map<uint32_t, VkVaTraceRecord> configs;
    std::map<uint32_t, VkVaCaptureEncoder> encoders;
    // The source frame each surface holds, by its last upload.
    std::map<uint32_t, int32_t> surfaceFrames;
    uint32_t firstContext = 0;
    bool haveContext = false;

    VkSharedBaseObj<enc::IEncodeContext> context;
    VkSharedBaseObj<VulkanVideoImagePool> inputPool;
    Uploader uploader;
    enc::EncodeFormat configured;
    std::deque<Pending> pending;
    uint32_t pictures = 0;
    uint32_t encoded = 0;
    uint32_t failures = 0;
    uint32_t unmatched = 0;
    uint64_t codedBytes = 0;

    // --faults: the first pictures of the first context, translated, with their source frames.
    constexpr size_t kFaultPictures = 12;
    std::vector<FaultPicture> faultPictures;

    HiddenFrames hidden;
    // An AV1 frame encoded hidden waits for the next frame: a temporal unit holds one shown frame, as
    // in the client's output.
    std::vector<uint8_t> hiddenBytes;
    auto drainOne = [&]() {
        Pending p = std::move(pending.front());
        pending.pop_front();
        enc::EncodeFeedback feedback;
        const VkResult status = context->GetFeedback(p.id, UINT64_MAX, &feedback);
        const bool complete = (status == VK_SUCCESS) && (feedback.status == VK_QUERY_RESULT_STATUS_COMPLETE_KHR);
        if (report) {
            fprintf(report, "pic %u frame %d status %d result %d prefix %u coded %u\n", p.index, p.frame, feedback.status, status,
                    feedback.prefixBytes, feedback.codedBytes);
        }
        if (!complete) {
            fprintf(stderr, "picture %u: VkResult %d, status %d\n", p.index, status, feedback.status);
            failures++;
            return;
        }
        if (!signals.Reached(p.signalValue)) {
            fprintf(stderr, "picture %u: the input's signal semaphore is at %llu, below %llu\n", p.index,
                    static_cast<unsigned long long>(signals.Value()), static_cast<unsigned long long>(p.signalValue));
            failures++;
            return;
        }
        codedBytes += feedback.codedBytes;
        encoded++;
        if (codec != VkVaCaptureCodec::AV1) {
            stream.Write(feedback.bytes);
            return;
        }
        hiddenBytes.insert(hiddenBytes.end(), feedback.bytes.begin(), feedback.bytes.end());
        if (p.shown) {
            stream.Write(hiddenBytes);
            hiddenBytes.clear();
        }
        for (const std::vector<uint8_t>& header : hidden.After(p)) {
            stream.Write(header);
        }
    };

    VkVaTraceRecord r;
    while (reader.Next(&r, &error)) {
        if (r.kind == VkVaTraceKind::Config) {
            configs[r.id] = r;
        } else if (r.kind == VkVaTraceKind::Context) {
            VkVaCaptureEncoder encoder;
            if (VkVaCaptureEncoderOf(r, configs, &encoder) && (encoder.codec == codec)) {
                if (!haveContext) {
                    firstContext = r.id;
                    haveContext = true;
                }
                encoders[r.id] = std::move(encoder);
            }
        } else if (r.kind == VkVaTraceKind::DestroySurfaces) {
            for (auto& [id, encoder] : encoders) {
                for (uint32_t surface : r.ids) {
                    encoder.Forget(surface);
                }
            }
        } else if (r.kind == VkVaTraceKind::Upload) {
            const int32_t frame = source.FrameOf(r.fourcc, r.hash);
            surfaceFrames[r.target] = frame;
            if (frame < 0) {
                unmatched++;
            }
        } else if ((r.kind == VkVaTraceKind::Picture) && haveContext && (r.id == firstContext)) {
            VkVaCaptureEncoder& encoder = encoders[r.id];
            const VkVaEncodeInput in = VkVaCaptureInputOf(r);
            enc::EncodePacket packet;
            std::string reason;
            if (encoder.Translate(in, &packet, &reason) != VA_STATUS_SUCCESS) {
                fprintf(stderr, "picture %u: %s\n", pictures, reason.c_str());
                failures++;
                pictures++;
                continue;
            }
            if (o.faults) {
                const auto held = surfaceFrames.find(in.input);
                if ((held != surfaceFrames.end()) && (held->second >= 0) && (faultPictures.size() < kFaultPictures)) {
                    faultPictures.push_back({std::move(packet), static_cast<size_t>(held->second)});
                }
                pictures++;
                continue;
            }
            if (!context) {
                enc::CreateEncodeContext(&dev, context);
            }
            if (!inputPool || (packet.format != configured)) {
                while (!pending.empty()) {
                    drainOne();
                }
                enc::EncodeConfiguration configuration;
                result = context->Configure(packet.format, &configuration);
                if (result != VK_SUCCESS) {
                    fprintf(stderr, "picture %u: Configure: VkResult %d\n", pictures, result);
                    failures++;
                    break;
                }
                configured = packet.format;
                inputPool.reset();
                result = VulkanVideoImagePool::Create(&dev, inputPool);
                if (result == VK_SUCCESS) {
                    result = inputPool->Configure(&dev, o.depth + 1, configuration.inputFormat, configuration.inputExtent,
                                                  VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                                  static_cast<uint32_t>(dev.GetVideoEncodeQueueFamilyIdx()),
                                                  VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, configuration.pProfile,
                                                  VK_IMAGE_ASPECT_COLOR_BIT, false, false, false);
                }
                if (result == VK_SUCCESS) {
                    result = uploader.Configure(&dev, configuration.inputFormat, configuration.inputExtent);
                }
                if (result != VK_SUCCESS) {
                    fprintf(stderr, "picture %u: input images: VkResult %d\n", pictures, result);
                    failures++;
                    break;
                }
                if (!streamOpen) {
                    streamOpen = stream.Open(o.out, codec == VkVaCaptureCodec::AV1, packet.format.codedExtent.width,
                                             packet.format.codedExtent.height);
                    if (!streamOpen) {
                        fprintf(stderr, "cannot write %s\n", o.out);
                        return 1;
                    }
                }
            }
            if (pending.size() >= o.depth) {
                drainOne();
            }
            Pending p;
            p.index = pictures++;
            p.shown = (codec != VkVaCaptureCodec::AV1) || packet.av1.info.flags.show_frame;
            p.refreshFrameFlags = packet.av1.info.refresh_frame_flags;
            const auto held = surfaceFrames.find(in.input);
            p.frame = (held != surfaceFrames.end()) ? held->second : -1;
            if (p.frame < 0) {
                fprintf(stderr, "picture %u: surface 0x%x holds no source frame\n", p.index, in.input);
                failures++;
                continue;
            }
            if (!inputPool->GetAvailableImage(p.input, VK_IMAGE_LAYOUT_UNDEFINED)) {
                fprintf(stderr, "picture %u: no input image\n", p.index);
                failures++;
                break;
            }
            VkSharedBaseObj<VkImageResourceView> view;
            p.input->GetImageView(view);
            const VkImage image = view->GetImageResource()->GetImage();
            const uint32_t layer = view->GetImageSubresourceRange().baseArrayLayer;
            result = uploader.Upload(source, static_cast<size_t>(p.frame), image, layer);
            if (result != VK_SUCCESS) {
                fprintf(stderr, "picture %u: upload: VkResult %d\n", p.index, result);
                failures++;
                break;
            }
            enc::EncodeInputPicture input;
            input.image = image;
            input.view = view->GetImageView();
            input.extent = ExtentOf(*view);
            input.baseArrayLayer = layer;
            input.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            input.signalSemaphore = signals.Semaphore();
            input.signalValue = ++signaled;
            p.signalValue = input.signalValue;
            enc::EncodeSubmission submission;
            result = context->SubmitPicture(packet, input, &submission);
            p.id = submission.pictureId;
            if (result != VK_SUCCESS) {
                fprintf(stderr, "picture %u: SubmitPicture: VkResult %d\n", p.index, result);
                failures++;
                continue;
            }
            pending.push_back(std::move(p));
        }
    }
    if (o.faults) {
        if (faultPictures.empty() || (failures != 0)) {
            fprintf(stderr, "%s: no pictures for the scenarios (%u refused)\n", o.capture, failures);
            return 1;
        }
        FaultRunner runner(&dev, source, std::move(faultPictures), o, report);
        result = runner.Prepare();
        if (result != VK_SUCCESS) {
            fprintf(stderr, "the scenarios' input images: VkResult %d\n", result);
            return 1;
        }
        const uint32_t failed = runner.Run();
        if (report) {
            fclose(report);
        }
        fprintf(stderr, "%u fault scenarios failed\n", failed);
        return failed ? 1 : 0;
    }
    while (!pending.empty()) {
        drainOne();
    }
    if (!hiddenBytes.empty()) {
        stream.Write(hiddenBytes);
    }
    context.reset();
    stream.Close();
    if (report) {
        fclose(report);
    }
    if (!error.empty()) {
        fprintf(stderr, "%s: %s\n", o.capture, error.c_str());
        return 1;
    }
    fprintf(stderr, "%u pictures, %u encoded, %u failed, %u uploads unmatched, %llu coded bytes\n", pictures, encoded, failures,
            unmatched, static_cast<unsigned long long>(codedBytes));
    return (failures || (pictures == 0) || (encoded != pictures)) ? 1 : 0;
}

#endif  // VA_API_SUPPORT
