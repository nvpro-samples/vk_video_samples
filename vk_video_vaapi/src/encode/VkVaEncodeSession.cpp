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

#if VA_API_SUPPORT

#include "VkVaEncodeSession.h"

#include "vkvideo_encoder/VkVideoEncodeDeltaMap.h"

#include <va/va_enc_av1.h>
#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>

#include <algorithm>
#include <cstring>
#include <string>

#include "VkCodecUtils/VulkanDeviceContext.h"
#include "VkVaDriver.h"
#include "VkVideoCore/VkVideoCoreProfile.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

// A coded buffer: the encode that writes it, and that encode's output once read. vaMapBuffer's
// segment points into the output.
class CodedBuffer final : public VkVaBackendState {
   public:
    std::mutex mutex;
    VkSharedBaseObj<enc::IEncodeContext> context;
    uint64_t pictureId = 0;  // 0: no encode wrote the buffer
    bool collected = false;
    VkResult result = VK_SUCCESS;
    enc::EncodeFeedback feedback;
    VACodedBufferSegment segment = {};

    // Reads the encode's output, waiting up to timeoutNs: VK_TIMEOUT when the encode is not complete.
    VkResult Collect(uint64_t timeoutNs) {
        if (collected || (pictureId == 0)) {
            return result;
        }
        const VkResult collect = context->GetFeedback(pictureId, timeoutNs, &feedback);
        if (collect == VK_TIMEOUT) {
            return collect;
        }
        collected = true;
        result = collect;
        return result;
    }

    // A new encode writes the buffer; the output of the encode that wrote it before, unread, goes.
    void Assign(const VkSharedBaseObj<enc::IEncodeContext>& encodeContext, uint64_t id) {
        Collect(UINT64_MAX);
        context = encodeContext;
        pictureId = id;
        collected = false;
        result = VK_SUCCESS;
        feedback = enc::EncodeFeedback();
        segment = {};
    }
};

CodedBuffer* StateOf(VkVaBuffer& buffer) { return static_cast<CodedBuffer*>(buffer.backend.get()); }

// The coded buffer a picture's parameters name; VA_INVALID_ID when they are missing or short.
template <typename PictureParameters>
VABufferID CodedBufferIn(const VkVaBuffer& buffer) {
    PictureParameters parameters;
    if (buffer.Size() < sizeof(parameters)) {
        return VA_INVALID_ID;
    }
    memcpy(&parameters, buffer.data.data(), sizeof(parameters));
    return parameters.coded_buf;
}

// The session's profile is one a translator encodes (Create): H.264, H.265 or AV1 Profile 0.
VABufferID CodedBufferOf(VAProfile profile, const VkVaPicture& picture) {
    for (const std::shared_ptr<VkVaBuffer>& buffer : picture.buffers) {
        if (!buffer || (buffer->type != VAEncPictureParameterBufferType)) {
            continue;
        }
        if ((profile == VAProfileH264ConstrainedBaseline) || (profile == VAProfileH264Main) || (profile == VAProfileH264High)) {
            return CodedBufferIn<VAEncPictureParameterBufferH264>(*buffer);
        }
        if ((profile == VAProfileHEVCMain) || (profile == VAProfileHEVCMain10)) {
            return CodedBufferIn<VAEncPictureParameterBufferHEVC>(*buffer);
        }
        return CodedBufferIn<VAEncPictureParameterBufferAV1>(*buffer);
    }
    return VA_INVALID_ID;
}

}  // namespace

std::vector<VkVaEncodeProbe> VkVaProbeEncode(const VulkanDeviceContext& dev, VkVideoCodecOperationFlagsKHR codecs,
                                             const std::function<bool(const VkVideoFormatPropertiesKHR&)>& accepts) {
    std::vector<VkVaEncodeProbe> probes;
    if (dev.GetVideoEncodeQueueFamilyIdx() < 0) {
        return probes;
    }
    std::vector<VkVaEncodeProfile> profiles;
    for (const auto& [profile, entrypoint] : VkVaEncodeConfigurations()) {
        for (const uint32_t rtFormat : {VA_RT_FORMAT_YUV420, VA_RT_FORMAT_YUV420_10}) {
            VkVaEncodeProfile encodeProfile;
            if (VkVaEncodeProfileOf(profile, entrypoint, rtFormat, &encodeProfile) && (codecs & encodeProfile.codecOperation) &&
                (std::find(profiles.begin(), profiles.end(), encodeProfile) == profiles.end())) {
                profiles.push_back(encodeProfile);
            }
        }
    }
    const VkPhysicalDevice physicalDevice = dev.getPhysicalDevice();
    const bool quantizationMaps = dev.FindRequiredDeviceExtension(VK_KHR_VIDEO_ENCODE_QUANTIZATION_MAP_EXTENSION_NAME) != nullptr;
    const bool intraRefresh = dev.FindRequiredDeviceExtension(VK_KHR_VIDEO_ENCODE_INTRA_REFRESH_EXTENSION_NAME) != nullptr;
    VkPhysicalDeviceDriverProperties driver = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    VkPhysicalDeviceProperties2 properties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
    dev.GetPhysicalDeviceProperties2(physicalDevice, &properties);
    for (const VkVaEncodeProfile& encodeProfile : profiles) {
        VkVaEncodeProbe probe;
        probe.profile = encodeProfile;
        probe.driverID = driver.driverID;
        VkVideoEncodeUsageInfoKHR usage = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_USAGE_INFO_KHR};
        usage.tuningMode = encodeProfile.tuningMode;
        const VkVideoCoreProfile profile(encodeProfile.codecOperation, encodeProfile.chromaSubsampling, encodeProfile.bitDepth,
                                         encodeProfile.bitDepth, encodeProfile.stdProfile,
                                         VK_VIDEO_DECODE_H264_PICTURE_LAYOUT_PROGRESSIVE_KHR, usage);
        switch (encodeProfile.codecOperation) {
            case VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR:
                probe.codec.h264 = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_CAPABILITIES_KHR};
                probe.encodeCapabilities.pNext = &probe.codec.h264;
                break;
            case VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR:
                probe.codec.h265 = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_CAPABILITIES_KHR};
                probe.encodeCapabilities.pNext = &probe.codec.h265;
                break;
            default:
                probe.codec.av1 = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_CAPABILITIES_KHR};
                probe.encodeCapabilities.pNext = &probe.codec.av1;
                break;
        }
        // The structures of the encode extensions the device has, after the codec's (each may only be
        // chained when its extension is enabled).
        VkVideoEncodeQuantizationMapCapabilitiesKHR mapCaps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_QUANTIZATION_MAP_CAPABILITIES_KHR};
        VkVideoEncodeH264QuantizationMapCapabilitiesKHR h264Map = {
            VK_STRUCTURE_TYPE_VIDEO_ENCODE_H264_QUANTIZATION_MAP_CAPABILITIES_KHR};
        VkVideoEncodeH265QuantizationMapCapabilitiesKHR h265Map = {
            VK_STRUCTURE_TYPE_VIDEO_ENCODE_H265_QUANTIZATION_MAP_CAPABILITIES_KHR};
        VkVideoEncodeAV1QuantizationMapCapabilitiesKHR av1Map = {
            VK_STRUCTURE_TYPE_VIDEO_ENCODE_AV1_QUANTIZATION_MAP_CAPABILITIES_KHR};
        VkVideoEncodeIntraRefreshCapabilitiesKHR refreshCaps = {VK_STRUCTURE_TYPE_VIDEO_ENCODE_INTRA_REFRESH_CAPABILITIES_KHR};
        void** tail = &probe.codec.h264.pNext;  // the codec member's pNext: the same place in each
        if (quantizationMaps) {
            *tail = &mapCaps;
            void* codecMap =
                (encodeProfile.codecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR)   ? static_cast<void*>(&h264Map)
                : (encodeProfile.codecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR) ? static_cast<void*>(&h265Map)
                                                                                                 : static_cast<void*>(&av1Map);
            mapCaps.pNext = codecMap;
            tail = reinterpret_cast<void**>(&static_cast<VkBaseOutStructure*>(codecMap)->pNext);
        }
        if (intraRefresh) {
            *tail = &refreshCaps;
        }
        probe.capabilities.pNext = &probe.encodeCapabilities;
        const VkResult result =
            dev.GetPhysicalDeviceVideoCapabilitiesKHR(physicalDevice, profile.GetProfile(), &probe.capabilities);
        probe.capabilities.pNext = nullptr;
        probe.encodeCapabilities.pNext = nullptr;
        probe.codec.h264.pNext = nullptr;
        if (result != VK_SUCCESS) {
            continue;
        }
        if (intraRefresh) {
            probe.intraRefreshModes = refreshCaps.intraRefreshModes;
            probe.maxIntraRefreshCycleDuration = refreshCaps.maxIntraRefreshCycleDuration;
            probe.maxIntraRefreshActiveReferences = refreshCaps.maxIntraRefreshActiveReferencePictures;
        }
        const VkVideoProfileListInfoKHR profileList = {VK_STRUCTURE_TYPE_VIDEO_PROFILE_LIST_INFO_KHR, nullptr, 1,
                                                       profile.GetProfile()};
        const VkPhysicalDeviceVideoFormatInfoKHR info = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR, &profileList,
                                                         VK_IMAGE_USAGE_VIDEO_ENCODE_SRC_BIT_KHR};
        uint32_t count = 0;
        if ((dev.GetPhysicalDeviceVideoFormatPropertiesKHR(physicalDevice, &info, &count, nullptr) == VK_SUCCESS) && (count > 0)) {
            std::vector<VkVideoFormatPropertiesKHR> formats(count, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
            if (dev.GetPhysicalDeviceVideoFormatPropertiesKHR(physicalDevice, &info, &count, formats.data()) == VK_SUCCESS) {
                for (uint32_t i = 0; i < count; i++) {
                    if (!accepts || accepts(formats[i])) {
                        probe.inputFormats.push_back(formats[i].format);
                    }
                }
            }
        }
        // The quantization delta map: its range, largest extent, format and texel size.
        if (quantizationMaps && (probe.encodeCapabilities.flags & VK_VIDEO_ENCODE_CAPABILITY_QUANTIZATION_DELTA_MAP_BIT_KHR)) {
            switch (encodeProfile.codecOperation) {
                case VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR:
                    probe.minDelta = h264Map.minQpDelta;
                    probe.maxDelta = h264Map.maxQpDelta;
                    break;
                case VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR:
                    probe.minDelta = h265Map.minQpDelta;
                    probe.maxDelta = h265Map.maxQpDelta;
                    break;
                default:
                    probe.minDelta = av1Map.minQIndexDelta;
                    probe.maxDelta = av1Map.maxQIndexDelta;
                    break;
            }
            probe.maxDeltaMapExtent = mapCaps.maxQuantizationMapExtent;
            const VkPhysicalDeviceVideoFormatInfoKHR mapInfo = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VIDEO_FORMAT_INFO_KHR,
                                                                &profileList,
                                                                VK_IMAGE_USAGE_VIDEO_ENCODE_QUANTIZATION_DELTA_MAP_BIT_KHR};
            uint32_t mapCount = 0;
            if ((dev.GetPhysicalDeviceVideoFormatPropertiesKHR(physicalDevice, &mapInfo, &mapCount, nullptr) == VK_SUCCESS) &&
                (mapCount > 0)) {
                std::vector<VkVideoFormatQuantizationMapPropertiesKHR> texels(
                    mapCount, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_QUANTIZATION_MAP_PROPERTIES_KHR});
                std::vector<VkVideoFormatPropertiesKHR> formats(mapCount, {VK_STRUCTURE_TYPE_VIDEO_FORMAT_PROPERTIES_KHR});
                for (uint32_t i = 0; i < mapCount; i++) {
                    formats[i].pNext = &texels[i];
                }
                if (dev.GetPhysicalDeviceVideoFormatPropertiesKHR(physicalDevice, &mapInfo, &mapCount, formats.data()) ==
                    VK_SUCCESS) {
                    // A format the encode context writes maps in, linear, which the host writes: R8_SINT,
                    // R16_SINT or R32_SINT (DeltaMapTexelBytes), the first the query lists.
                    for (uint32_t i = 0; i < mapCount; i++) {
                        if ((vk::video::enc::DeltaMapTexelBytes(formats[i].format) != 0) &&
                            (formats[i].imageTiling == VK_IMAGE_TILING_LINEAR)) {
                            probe.deltaMapFormat = formats[i].format;
                            probe.deltaMapTexelSize = texels[i].quantizationMapTexelSize;
                            break;
                        }
                    }
                }
            }
        }
        probes.push_back(probe);
    }
    return probes;
}

VAStatus VkVaEncodeSession::Create(const VulkanDeviceContext* dev, const VkVaContext& context,
                                   std::unique_ptr<VkVaEncodeSession>* session) {
    VkVaEncodeConfig config;
    config.profile = context.config->profile;
    config.entrypoint = context.config->entrypoint;
    config.rtFormat = context.config->rtFormat;
    config.width = static_cast<uint32_t>(context.width);
    config.height = static_cast<uint32_t>(context.height);
    for (const VAConfigAttrib& attribute : context.config->attributes) {
        if (attribute.type == VAConfigAttribRateControl) {
            config.rateControl = attribute.value;
        } else if (attribute.type == VAConfigAttribEncPackedHeaders) {
            config.packedHeaders = attribute.value;
        } else if (attribute.type == VAConfigAttribEncQualityRange) {
            config.qualityLevels = attribute.value;
        } else if (attribute.type == VAConfigAttribEncRateControlExt) {
            VAConfigAttribValEncRateControlExt ext = {};
            ext.value = attribute.value;
            config.rateControlLayers =
                ext.bits.temporal_layer_bitrate_control_flag ? ext.bits.max_num_temporal_layers_minus1 + 1 : 1;
        }
    }
    std::unique_ptr<VkVaEncodeSession> created(new VkVaEncodeSession());
    created->m_profile = config.profile;
    VkVaEncodeProfile profile;
    if (!VkVaEncodeProfileOf(config.profile, config.entrypoint, config.rtFormat, &profile)) {
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }
    VkResult result = enc::CreateEncodeContext(dev, created->m_context);
    if (result != VK_SUCCESS) {
        return VkVaEncodeStatusOf(result);
    }
    // The device's encode session from vaCreateContext on, not from the first picture: an application
    // learns here, where it can still fall back, that the device has no session left or cannot encode
    // the configuration at the context's size. One DPB slot and one active reference keep it small (a
    // session has both or neither, VUID-VkVideoSessionCreateInfoKHR-maxDpbSlots-04850); the first
    // picture's parameter sets size the session again. The session's configuration tells the translator
    // whether the device takes quantization delta maps and intra refresh.
    if ((config.width != 0) && (config.height != 0)) {
        enc::EncodeFormat reservation;
        reservation.codec = profile.codecOperation;
        reservation.stdProfile = profile.stdProfile;
        reservation.chromaSubsampling = profile.chromaSubsampling;
        reservation.bitDepth = profile.bitDepth;
        reservation.tuningMode = profile.tuningMode;
        reservation.codedExtent = {config.width, config.height};
        reservation.dpbSlotCount = 1;
        reservation.maxActiveReferences = 1;
        enc::EncodeConfiguration configuration;
        result = created->m_context->Configure(reservation, &configuration);
        if (result != VK_SUCCESS) {
            return VkVaEncodeStatusOf(result);
        }
        config.deltaMap = configuration.deltaMap;
        config.intraRefreshMode = configuration.intraRefreshMode;
        config.maxIntraRefreshCycle = configuration.maxIntraRefreshCycle;
        config.intraRefreshRowHeight = configuration.intraRefreshRowHeight;
    }
    // The profile's capabilities the translator keeps to: the temporal layers the codec codes (H.264 and
    // H.265; AV1 keeps one), the H.265 CTB and transform block sizes, and on RADV the H.265 SPS's transform
    // hierarchy depth.
    if ((profile.codecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H264_BIT_KHR) ||
        (profile.codecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR)) {
        const bool h265 = (profile.codecOperation == VK_VIDEO_CODEC_OPERATION_ENCODE_H265_BIT_KHR);
        VkPhysicalDeviceDriverProperties driver = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 properties = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
        dev->GetPhysicalDeviceProperties2(dev->getPhysicalDevice(), &properties);
        for (const VkVaEncodeProbe& probe : VkVaProbeEncode(*dev, profile.codecOperation)) {
            if (probe.profile == profile) {
                config.maxTemporalLayers =
                    std::max<uint32_t>(h265 ? probe.codec.h265.maxSubLayerCount : probe.codec.h264.maxTemporalLayerCount, 1);
                config.h265MinTransformDepth = h265 ? VkVaH265MinTransformDepth(driver.driverID, probe.codec.h265) : 0;
                config.h265MaxSliceSegments = h265 ? VkVaH265MaxSliceSegments(driver.driverID, probe.codec.h265) : 0;
                config.h265CtbSizes = h265 ? probe.codec.h265.ctbSizes : 0;
                config.h265TransformBlockSizes = h265 ? probe.codec.h265.transformBlockSizes : 0;
            }
        }
    }
    created->m_translator = VkVaEncodeTranslator::Create(config);
    if (!created->m_translator) {
        return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
    }
    *session = std::move(created);
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaEncodeSession::EndPicture(VkVaDriver& driver, const VkVaPicture& picture, const enc::EncodeInputPicture& input,
                                       enc::EncodeSubmission* submission, VkResult* result) {
    std::lock_guard<std::mutex> lock(m_mutex);
    *result = VK_SUCCESS;
    VkVaEncodeInput in;
    in.input = picture.target;
    for (const std::shared_ptr<VkVaBuffer>& buffer : picture.buffers) {
        VkVaEncodeBuffer view;
        view.type = buffer->type;
        view.elementSize = buffer->elementSize;
        view.numElements = buffer->numElements;
        view.data = buffer->data.data();
        in.buffers.push_back(view);
    }
    const std::shared_ptr<VkVaBuffer> coded = driver.buffers.Find(CodedBufferOf(m_profile, picture));
    if (!coded || (coded->type != VAEncCodedBufferType) || !coded->backend) {
        driver.Log(VkVaLogLevel::Error, "vaEndPicture: the picture names no coded buffer\n");
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    enc::EncodePacket packet;
    std::string reason;
    // The translator's notes of this picture (what it substituted or derived) at the info level.
    const size_t notesBefore = m_translator->Notes().size();
    const VAStatus translated = m_translator->Translate(in, &packet, &reason);
    for (size_t i = notesBefore; i < m_translator->Notes().size(); i++) {
        driver.Log(VkVaLogLevel::Info, "vaEndPicture: %s\n", m_translator->Notes()[i].c_str());
    }
    if (translated != VA_STATUS_SUCCESS) {
        driver.Log(VkVaLogLevel::Error, "vaEndPicture: %s\n", reason.c_str());
        return translated;
    }
    // Filler stops where the client's coded buffer ends.
    packet.maxBytes = coded->Size();
    *result = m_context->SubmitPicture(packet, input, submission);
    if (*result != VK_SUCCESS) {
        driver.Log(VkVaLogLevel::Error, "vaEndPicture: the encode failed (%d)\n", *result);
        return VkVaEncodeStatusOf(*result);
    }
    CodedBuffer* state = StateOf(*coded);
    std::lock_guard<std::mutex> codedLock(state->mutex);
    state->Assign(m_context, submission->pictureId);
    return VA_STATUS_SUCCESS;
}

void VkVaEncodeSession::Forget(VASurfaceID surface) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_translator->Forget(surface);
}

VAStatus VkVaEncodeSession::CreateCodedBuffer(VkVaBuffer& buffer) {
    buffer.backend = std::make_unique<CodedBuffer>();
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaEncodeSession::MapCodedBuffer(VkVaBuffer& buffer, void** segments) {
    CodedBuffer* state = StateOf(buffer);
    std::lock_guard<std::mutex> lock(state->mutex);
    const VkResult result = state->Collect(UINT64_MAX);
    state->segment = {};
    if ((result != VK_SUCCESS) || ((state->pictureId != 0) && (state->feedback.status != VK_QUERY_RESULT_STATUS_COMPLETE_KHR))) {
        *segments = nullptr;
        return VA_STATUS_ERROR_ENCODING_ERROR;
    }
    state->segment.size = static_cast<uint32_t>(state->feedback.bytes.size());
    state->segment.buf = state->feedback.bytes.empty() ? nullptr : state->feedback.bytes.data();
    *segments = &state->segment;
    return VA_STATUS_SUCCESS;
}

VAStatus VkVaEncodeSession::SyncCodedBuffer(VkVaBuffer& buffer, uint64_t timeoutNs) {
    CodedBuffer* state = StateOf(buffer);
    std::lock_guard<std::mutex> lock(state->mutex);
    const VkResult result = state->Collect(timeoutNs);
    if (result == VK_TIMEOUT) {
        return VA_STATUS_ERROR_TIMEDOUT;
    }
    return (result == VK_SUCCESS) ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_ENCODING_ERROR;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
