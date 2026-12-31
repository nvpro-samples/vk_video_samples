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

#include "VkVaDriver.h"

#include <unistd.h>
#include <va/va_backend_vpp.h>
#include <va/va_enc_av1.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <new>

#include "VkVaVideoProc.h"

namespace vk {
namespace video {
namespace vaapi {

namespace {

// The attributes a decode configuration reports in vaQueryConfigAttributes. The list holds plain values:
// the private attribute is outside VAConfigAttribType's enumerators, and a constant expression may not
// convert it to that enumeration (clang rejects it, -Wenum-constexpr-conversion).
constexpr uint32_t kDecodeAttributes[] = {
    VAConfigAttribRTFormat,
    VAConfigAttribDecSliceMode,
    VAConfigAttribDecProcessing,
    VAConfigAttribMaxPictureWidth,
    VAConfigAttribMaxPictureHeight,
#if VKVA_SHARED_SURFACE_SYNC
    VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC,
#endif
};
// The attributes an encode configuration reports before its capability entry's own table. The first
// three hold the values the application chose.
constexpr VAConfigAttribType kEncodeAttributes[] = {
    VAConfigAttribRTFormat,        VAConfigAttribRateControl,      VAConfigAttribEncPackedHeaders,
    VAConfigAttribMaxPictureWidth, VAConfigAttribMaxPictureHeight,
};
// ctx->max_attributes: a configuration reports at most this many attributes.
constexpr int kMaxAttributes = 32;
// One buffer of one picture larger than this is refused: no VA client sends one.
constexpr uint64_t kMaxBufferBytes = 1ull << 30;

VkVaLogLevel LogLevelFromEnvironment() {
    const char* value = getenv("VULKAN_VA_LOG");
    if (!value) {
        return VkVaLogLevel::Error;
    }
    if (!strcmp(value, "warning") || !strcmp(value, "1")) {
        return VkVaLogLevel::Warning;
    }
    if (!strcmp(value, "info") || !strcmp(value, "2")) {
        return VkVaLogLevel::Info;
    }
    if (!strcmp(value, "debug") || !strcmp(value, "3")) {
        return VkVaLogLevel::Debug;
    }
    return VkVaLogLevel::Error;
}

std::string ProcessName() {
    std::ifstream comm("/proc/self/comm");
    std::string name;
    std::getline(comm, name);
    return name;
}

bool IsDecode(VAEntrypoint entrypoint) { return entrypoint == VAEntrypointVLD; }

bool IsEncode(VAEntrypoint entrypoint) { return (entrypoint == VAEntrypointEncSlice) || (entrypoint == VAEntrypointEncSliceLP); }

bool IsVideoProc(VAEntrypoint entrypoint) { return entrypoint == VAEntrypointVideoProc; }

// A value with exactly one bit set.
bool IsOneBit(uint32_t value) { return (value != 0) && ((value & (value - 1)) == 0); }

// The 32 bits of an enum field an application wrote. The value need not be an enumerator, and an enum
// lvalue holding a value outside the enum's range is undefined to read in C++, so the field is read as
// its bytes and compared with the enumerators as integers.
template <typename Enum>
uint32_t ClientEnum(const Enum& field) {
    static_assert(sizeof(Enum) == sizeof(uint32_t), "a VA enum is 32 bits");
    uint32_t value = 0;
    memcpy(&value, &field, sizeof(value));
    return value;
}

// The value of the attribute of type (a VAConfigAttribType's 32 bits) for an entry.
uint32_t AttributeValue(const VkVaProfileCaps& caps, uint32_t type) {
    switch (type) {
        case VAConfigAttribRTFormat:
            return caps.rtFormats;
        case VAConfigAttribDecSliceMode:
            return IsDecode(caps.entrypoint) ? VA_DEC_SLICE_MODE_NORMAL : VA_ATTRIB_NOT_SUPPORTED;
        case VAConfigAttribDecProcessing:
            return IsDecode(caps.entrypoint) ? VA_DEC_PROCESSING_NONE : VA_ATTRIB_NOT_SUPPORTED;
        case VAConfigAttribMaxPictureWidth:
            return caps.maxWidth;
        case VAConfigAttribMaxPictureHeight:
            return caps.maxHeight;
        default:
            return caps.AttributeOf(type);
    }
}

// The RT format a configuration gets when the application names none, or several: 8-bit 4:2:0 when
// the profile has it, else the lowest bit, which is the format of the profile's lowest bit depth.
uint32_t PreferredRtFormat(uint32_t formats) {
    if (formats & VA_RT_FORMAT_YUV420) {
        return VA_RT_FORMAT_YUV420;
    }
    return formats & (~formats + 1);
}

// The host layout of an image: planes of one format, rows aligned for any SIMD copy. A packed layout has
// one plane of whole pixels.
struct ImageLayout {
    uint32_t fourcc;
    uint32_t bytesPerSample;  // a pixel's bytes for a packed layout
    uint32_t planes;
};
constexpr ImageLayout kImageLayouts[] = {
    {VA_FOURCC_NV12, 1, 2},  // luma, interleaved chroma
    {VA_FOURCC_I420, 1, 3},  // luma, U, V
    {VA_FOURCC_YV12, 1, 3},  // luma, V, U
    {VA_FOURCC_P010, 2, 2},  // 16-bit samples, 10 bits used: luma, interleaved chroma
    {VA_FOURCC_P012, 2, 2},  // 12 bits used
    {VA_FOURCC_P016, 2, 2},  // 16 bits used
    {VA_FOURCC_RGBA, 4, 1},  // packed R, G, B, A bytes
    {VA_FOURCC_RGBX, 4, 1},  // packed R, G, B bytes and one unused
    {VA_FOURCC_BGRA, 4, 1},  // packed B, G, R, A bytes
    {VA_FOURCC_BGRX, 4, 1},  // packed B, G, R bytes and one unused
};

const ImageLayout* FindImageLayout(uint32_t fourcc) {
    for (const ImageLayout& layout : kImageLayouts) {
        if (layout.fourcc == fourcc) {
            return &layout;
        }
    }
    return nullptr;
}

std::atomic<uint32_t> g_captureCount{0};

// ---- Entry points ----

VAStatus Terminate(VADriverContextP ctx) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    delete driver;
    ctx->pDriverData = nullptr;
    return VA_STATUS_SUCCESS;
}

VAStatus QueryConfigProfiles(VADriverContextP ctx, VAProfile* profiles, int* count) {
    const VkVaCapabilities& caps = VkVaDriver::From(ctx)->backend->Capabilities();
    int n = 0;
    for (const VkVaProfileCaps& entry : caps.configs) {
        if (std::find(profiles, profiles + n, entry.profile) == profiles + n && n < ctx->max_profiles) {
            profiles[n++] = entry.profile;
        }
    }
    *count = n;
    return VA_STATUS_SUCCESS;
}

VAStatus QueryConfigEntrypoints(VADriverContextP ctx, VAProfile profile, VAEntrypoint* entrypoints, int* count) {
    const VkVaCapabilities& caps = VkVaDriver::From(ctx)->backend->Capabilities();
    int n = 0;
    for (const VkVaProfileCaps& entry : caps.configs) {
        if (entry.profile == profile && n < ctx->max_entrypoints) {
            entrypoints[n++] = entry.entrypoint;
        }
    }
    *count = n;
    return n ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
}

// The capability entry of (profile, entrypoint), or the status that says which half is unsupported.
VAStatus FindCaps(const VkVaCapabilities& caps, VAProfile profile, VAEntrypoint entrypoint, const VkVaProfileCaps** out) {
    *out = caps.Find(profile, entrypoint);
    if (*out) {
        return VA_STATUS_SUCCESS;
    }
    for (const VkVaProfileCaps& entry : caps.configs) {
        if (entry.profile == profile) {
            return VA_STATUS_ERROR_UNSUPPORTED_ENTRYPOINT;
        }
    }
    return VA_STATUS_ERROR_UNSUPPORTED_PROFILE;
}

VAStatus GetConfigAttributes(VADriverContextP ctx, VAProfile profile, VAEntrypoint entrypoint, VAConfigAttrib* attributes,
                             int count) {
    const VkVaProfileCaps* caps = nullptr;
    const VAStatus status = FindCaps(VkVaDriver::From(ctx)->backend->Capabilities(), profile, entrypoint, &caps);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    for (int i = 0; i < count; i++) {
        attributes[i].value = AttributeValue(*caps, ClientEnum(attributes[i].type));
    }
    return VA_STATUS_SUCCESS;
}

VAStatus CreateConfig(VADriverContextP ctx, VAProfile profile, VAEntrypoint entrypoint, VAConfigAttrib* attributes, int count,
                      VAConfigID* id) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    const VkVaProfileCaps* caps = nullptr;
    VAStatus status = FindCaps(driver->backend->Capabilities(), profile, entrypoint, &caps);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    auto config = std::make_shared<VkVaConfig>();
    config->profile = profile;
    config->entrypoint = entrypoint;
    config->caps = caps;
    config->rtFormat = PreferredRtFormat(caps->rtFormats);
#if VKVA_SHARED_SURFACE_SYNC
    // The client chose a shared-surface completion mode (va_vulkan.h).
    bool sharedSurfaceSyncChosen = false;
#endif
    // An encode configuration's rate control and packed headers: the application's choice, else the
    // first supported mode (VA_RC_CQP where it is offered) and no packed header.
    const uint32_t rateControlModes = IsEncode(entrypoint) ? caps->AttributeOf(VAConfigAttribRateControl) : VA_ATTRIB_NOT_SUPPORTED;
    uint32_t rateControl = VA_ATTRIB_NOT_SUPPORTED;
    if (rateControlModes != VA_ATTRIB_NOT_SUPPORTED) {
        rateControl = (rateControlModes & VA_RC_CQP) ? VA_RC_CQP : (rateControlModes & (~rateControlModes + 1));
    }
    const uint32_t packedHeaderTypes =
        IsEncode(entrypoint) ? caps->AttributeOf(VAConfigAttribEncPackedHeaders) : VA_ATTRIB_NOT_SUPPORTED;
    uint32_t packedHeaders = (packedHeaderTypes != VA_ATTRIB_NOT_SUPPORTED) ? VA_ENC_PACKED_HEADER_NONE : VA_ATTRIB_NOT_SUPPORTED;
#if VKVA_ENCODE_SYNC
    // The encode-sync bits the client named (va_vulkan.h), or VA_ATTRIB_NOT_SUPPORTED.
    uint32_t encodeSync = VA_ATTRIB_NOT_SUPPORTED;
#endif
    // VAConfigAttribEncRateControlExt as the client chose it; the entry's offer when it chose none.
    uint32_t rateControlExt = VA_ATTRIB_NOT_SUPPORTED;
    // An attribute value outside the set the entry supports, any value of an attribute the entry does not
    // report included, is an invalid value; an RT format the entry lacks is an unsupported RT format.
    // libva-utils' test_va_api checks both, and Intel's driver answers so.
    for (int i = 0; i < count; i++) {
        const VAConfigAttrib& attribute = attributes[i];
        const uint32_t type = ClientEnum(attribute.type);
        switch (type) {
            case VAConfigAttribRTFormat:
                if (!(attribute.value & caps->rtFormats)) {
                    return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
                }
                config->rtFormat = PreferredRtFormat(attribute.value & caps->rtFormats);
                break;
            case VAConfigAttribDecSliceMode:
                if (!IsDecode(entrypoint) || !(attribute.value & VA_DEC_SLICE_MODE_NORMAL)) {
                    return VA_STATUS_ERROR_INVALID_VALUE;
                }
                break;
            case VAConfigAttribDecProcessing:
                if (!IsDecode(entrypoint) || attribute.value != VA_DEC_PROCESSING_NONE) {
                    return VA_STATUS_ERROR_INVALID_VALUE;
                }
                break;
            case VAConfigAttribMaxPictureWidth:
            case VAConfigAttribMaxPictureHeight:
                // Reported, not chosen: any value up to the reported one is accepted.
                if (attribute.value > AttributeValue(*caps, type)) {
                    return VA_STATUS_ERROR_INVALID_VALUE;
                }
                break;
#if VKVA_SHARED_SURFACE_SYNC
            case VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC: {
                // One of the modes the decode entry reports (va_vulkan.h).
                const uint32_t modes = caps->AttributeOf(type);
                if ((modes == VA_ATTRIB_NOT_SUPPORTED) || !IsOneBit(attribute.value) || !(attribute.value & modes)) {
                    driver->Log(VkVaLogLevel::Warning, "vaCreateConfig: shared surface sync 0x%x is not supported\n",
                                attribute.value);
                    return VA_STATUS_ERROR_INVALID_VALUE;
                }
                config->sharedSurfaceSync = attribute.value;
                sharedSurfaceSyncChosen = true;
                break;
            }
#endif
            case VAConfigAttribRateControl:
                // One mode of those the entry offers. An entry without rate control takes only the
                // value VA_ATTRIB_NOT_SUPPORTED, as for any attribute it does not report.
                if ((rateControlModes == VA_ATTRIB_NOT_SUPPORTED) && (attribute.value == VA_ATTRIB_NOT_SUPPORTED)) {
                    break;
                }
                if ((rateControlModes == VA_ATTRIB_NOT_SUPPORTED) || !IsOneBit(attribute.value) ||
                    !(attribute.value & rateControlModes)) {
                    driver->Log(VkVaLogLevel::Warning, "vaCreateConfig: rate control 0x%x is not supported\n", attribute.value);
                    return VA_STATUS_ERROR_INVALID_VALUE;
                }
                rateControl = attribute.value;
                break;
            case VAConfigAttribEncPackedHeaders:
                // Any set of the packed header types the entry offers, none included.
                if ((packedHeaderTypes == VA_ATTRIB_NOT_SUPPORTED) && (attribute.value == VA_ATTRIB_NOT_SUPPORTED)) {
                    break;
                }
                if ((packedHeaderTypes == VA_ATTRIB_NOT_SUPPORTED) || (attribute.value & ~packedHeaderTypes)) {
                    driver->Log(VkVaLogLevel::Warning, "vaCreateConfig: packed headers 0x%x are not supported\n", attribute.value);
                    return VA_STATUS_ERROR_INVALID_VALUE;
                }
                packedHeaders = attribute.value;
                break;
#if VKVA_ENCODE_SYNC
            case VKVA_CONFIG_ATTRIB_ENCODE_SYNC: {
                // Any set of the bits the encode entry reports (va_vulkan.h); the configuration behaves the same.
                const uint32_t modes = caps->AttributeOf(type);
                if ((modes == VA_ATTRIB_NOT_SUPPORTED) || (attribute.value & ~modes)) {
                    driver->Log(VkVaLogLevel::Warning, "vaCreateConfig: encode sync 0x%x is not supported\n", attribute.value);
                    return VA_STATUS_ERROR_INVALID_VALUE;
                }
                encodeSync = attribute.value;
                break;
            }
#endif
            case VAConfigAttribEncRateControlExt: {
                // At most the layers the entry offers, and the per-layer bitrate flag only where it is offered.
                const uint32_t offer =
                    IsEncode(entrypoint) ? caps->AttributeOf(VAConfigAttribEncRateControlExt) : VA_ATTRIB_NOT_SUPPORTED;
                VAConfigAttribValEncRateControlExt asked = {};
                VAConfigAttribValEncRateControlExt offered = {};
                asked.value = attribute.value;
                offered.value = offer;
                if ((offer == VA_ATTRIB_NOT_SUPPORTED) || (attribute.value == VA_ATTRIB_NOT_SUPPORTED) ||
                    (asked.bits.reserved != 0) ||
                    (asked.bits.max_num_temporal_layers_minus1 > offered.bits.max_num_temporal_layers_minus1) ||
                    (asked.bits.temporal_layer_bitrate_control_flag && !offered.bits.temporal_layer_bitrate_control_flag)) {
                    driver->Log(VkVaLogLevel::Warning, "vaCreateConfig: rate control extension 0x%x is not supported\n",
                                attribute.value);
                    return VA_STATUS_ERROR_INVALID_VALUE;
                }
                rateControlExt = attribute.value;
                break;
            }
            case VAConfigAttribEncInterlaced: {
                // A bit field of the interlaced modes the entry encodes: any of them, or none
                // (VA_ENC_INTERLACED_NONE, 0). An entry that reports only none takes only none.
                const uint32_t modes =
                    IsEncode(entrypoint) ? caps->AttributeOf(VAConfigAttribEncInterlaced) : VA_ATTRIB_NOT_SUPPORTED;
                if ((modes == VA_ATTRIB_NOT_SUPPORTED) || (attribute.value & ~modes)) {
                    driver->Log(VkVaLogLevel::Warning, "vaCreateConfig: interlaced mode 0x%x is not supported\n", attribute.value);
                    return VA_STATUS_ERROR_INVALID_VALUE;
                }
                break;
            }
            default:
                // Another attribute the entry reports is reported, not chosen: the application may
                // name it with any value.
                if ((attribute.value != VA_ATTRIB_NOT_SUPPORTED) && (caps->AttributeOf(type) == VA_ATTRIB_NOT_SUPPORTED)) {
                    driver->Log(VkVaLogLevel::Warning, "vaCreateConfig: attribute %u is not supported\n", type);
                    return VA_STATUS_ERROR_INVALID_VALUE;
                }
                break;
        }
    }
    if (IsEncode(entrypoint)) {
        for (VAConfigAttribType type : kEncodeAttributes) {
            uint32_t value = AttributeValue(*caps, type);
            if (type == VAConfigAttribRTFormat) {
                value = config->rtFormat;
            } else if (type == VAConfigAttribRateControl) {
                value = rateControl;
            } else if (type == VAConfigAttribEncPackedHeaders) {
                value = packedHeaders;
            }
            if (value != VA_ATTRIB_NOT_SUPPORTED) {
                config->attributes.push_back({type, value});
            }
        }
        for (const auto& [type, value] : caps->attributes) {
            // The encode-sync attribute only as the client named it: an attribute the client did not set is
            // reported with the value vaGetConfigAttributes gives (libva-utils' test_va_api checks it), and a
            // private one is not reported to a client that does not know it.
            uint32_t reported = value;
#if VKVA_ENCODE_SYNC
            if (static_cast<uint32_t>(type) == VKVA_CONFIG_ATTRIB_ENCODE_SYNC) {
                reported = encodeSync;
            }
#endif
            if ((type == VAConfigAttribEncRateControlExt) && (rateControlExt != VA_ATTRIB_NOT_SUPPORTED)) {
                reported = rateControlExt;
            }
            if ((type != VAConfigAttribRateControl) && (type != VAConfigAttribEncPackedHeaders) &&
                (reported != VA_ATTRIB_NOT_SUPPORTED) && (config->attributes.size() < static_cast<size_t>(kMaxAttributes))) {
                config->attributes.push_back({type, reported});
            }
        }
    } else {
        for (uint32_t attribute : kDecodeAttributes) {
            const VAConfigAttribType type = static_cast<VAConfigAttribType>(attribute);
            uint32_t value = AttributeValue(*caps, type);
            if (type == VAConfigAttribRTFormat) {
                value = config->rtFormat;
            }
#if VKVA_SHARED_SURFACE_SYNC
            else if (static_cast<uint32_t>(type) == VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC) {
                // The mode the client chose. A configuration made without one keeps END_PICTURE and does not
                // report the attribute: an attribute the client did not set is reported with the value
                // vaGetConfigAttributes gives, here the bit field of every mode, which no configuration has
                // (libva-utils' test_va_api checks it).
                value = sharedSurfaceSyncChosen ? config->sharedSurfaceSync : VA_ATTRIB_NOT_SUPPORTED;
            }
#endif
            if (value != VA_ATTRIB_NOT_SUPPORTED) {
                config->attributes.push_back({type, value});
            }
        }
    }
    *id = driver->configs.Insert(config);
    if (*id == VA_INVALID_ID) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    if (driver->capture.IsOpen()) {
        VkVaTraceRecord record;
        record.kind = VkVaTraceKind::Config;
        record.id = *id;
        record.profile = profile;
        record.entrypoint = entrypoint;
        record.rtFormat = config->rtFormat;
        for (const VAConfigAttrib& attribute : config->attributes) {
            record.attributes.emplace_back(attribute.type, attribute.value);
        }
        driver->capture.Write(record);
    }
    return VA_STATUS_SUCCESS;
}

VAStatus DestroyConfig(VADriverContextP ctx, VAConfigID id) {
    return VkVaDriver::From(ctx)->configs.Remove(id) ? VA_STATUS_SUCCESS : VA_STATUS_ERROR_INVALID_CONFIG;
}

VAStatus QueryConfigAttributes(VADriverContextP ctx, VAConfigID id, VAProfile* profile, VAEntrypoint* entrypoint,
                               VAConfigAttrib* attributes, int* count) {
    std::shared_ptr<VkVaConfig> config = VkVaDriver::From(ctx)->configs.Find(id);
    if (!config) {
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }
    *profile = config->profile;
    *entrypoint = config->entrypoint;
    const int n = std::min(static_cast<int>(config->attributes.size()), ctx->max_attributes);
    std::copy(config->attributes.begin(), config->attributes.begin() + n, attributes);
    *count = n;
    return VA_STATUS_SUCCESS;
}

// The first fourcc any profile uses for rtFormat, or 0 when no profile uses the format.
uint32_t DefaultFourcc(const VkVaCapabilities& caps, uint32_t rtFormat) {
    for (const VkVaProfileCaps& entry : caps.configs) {
        if (const uint32_t fourcc = entry.FourccOf(rtFormat)) {
            return fourcc;
        }
    }
    return 0;
}

// Whether fourcc is the layout of a surface of some RT format. The pixel format attribute names the
// surface's layout whatever supported RT format comes with it, as Intel's and Mesa's drivers take it:
// libva-utils' test_va_api creates surfaces with every RT format of a configuration and every pixel
// format of its surface attributes (YUV420 with P010, YUV420_10 with NV12). A picture of another bit
// depth than its surface is refused when it is decoded.
bool IsSurfaceFourcc(const VkVaCapabilities& caps, uint32_t fourcc) {
    for (const VkVaProfileCaps& entry : caps.configs) {
        for (const auto& [format, layout] : entry.fourccs) {
            if (layout == fourcc) {
                return true;
            }
        }
    }
    return false;
}

VAStatus DestroySurfacesById(VkVaDriver* driver, const VASurfaceID* ids, int count) {
    for (int i = 0; i < count; i++) {
        if (!driver->surfaces.Find(ids[i])) {
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
    }
    for (int i = 0; i < count; i++) {
        if (std::shared_ptr<VkVaSurface> surface = driver->surfaces.Remove(ids[i])) {
            driver->backend->DestroySurface(ids[i], *surface);
        }
    }
    if (driver->capture.IsOpen() && count > 0) {
        VkVaTraceRecord record;
        record.kind = VkVaTraceKind::DestroySurfaces;
        record.ids.assign(ids, ids + count);
        driver->capture.Write(record);
    }
    return VA_STATUS_SUCCESS;
}

VAStatus CreateSurfaces2(VADriverContextP ctx, unsigned int rtFormat, unsigned int width, unsigned int height, VASurfaceID* ids,
                         unsigned int count, VASurfaceAttrib* attributes, unsigned int attributeCount) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    const VkVaCapabilities& caps = driver->backend->Capabilities();
    VkVaSurfaceRequest request;
    request.rtFormat = rtFormat;
    request.width = width;
    request.height = height;
    request.fourcc = DefaultFourcc(caps, rtFormat);
    if (!request.fourcc) {
        return VA_STATUS_ERROR_UNSUPPORTED_RT_FORMAT;
    }
    for (unsigned int i = 0; i < attributeCount; i++) {
        const VASurfaceAttrib& attribute = attributes[i];
        if (!(attribute.flags & VA_SURFACE_ATTRIB_SETTABLE)) {
            continue;
        }
        const uint32_t valueType = ClientEnum(attribute.value.type);
        switch (ClientEnum(attribute.type)) {
            case VASurfaceAttribPixelFormat:
                if ((valueType != VAGenericValueTypeInteger) ||
                    !IsSurfaceFourcc(caps, static_cast<uint32_t>(attribute.value.value.i))) {
                    return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
                }
                request.fourcc = static_cast<uint32_t>(attribute.value.value.i);
                break;
            case VASurfaceAttribMemoryType:
                if (valueType != VAGenericValueTypeInteger) {
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                }
                request.memoryType = static_cast<uint32_t>(attribute.value.value.i);
                break;
            case VASurfaceAttribUsageHint:
                if (valueType != VAGenericValueTypeInteger) {
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                }
                request.usageHint = static_cast<uint32_t>(attribute.value.value.i);
                break;
            case VASurfaceAttribDRMFormatModifiers:
                if ((valueType != VAGenericValueTypePointer) || !attribute.value.value.p) {
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                }
                request.modifiers = static_cast<const VADRMFormatModifierList*>(attribute.value.value.p);
                break;
            case VASurfaceAttribExternalBufferDescriptor:
                if (valueType != VAGenericValueTypePointer) {
                    return VA_STATUS_ERROR_INVALID_PARAMETER;
                }
                request.externalDescriptor = attribute.value.value.p;
                break;
            default:
                break;
        }
    }
    if (width == 0 || height == 0 || width > caps.maxSurfaceWidth || height > caps.maxSurfaceHeight) {
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }
    for (unsigned int i = 0; i < count; i++) {
        auto surface = std::make_shared<VkVaSurface>();
        surface->rtFormat = rtFormat;
        surface->fourcc = request.fourcc;
        surface->width = width;
        surface->height = height;
        surface->usageHint = request.usageHint;
        request.externalIndex = i;
        VAStatus status = driver->backend->CreateSurface(*surface, request);
        if (status == VA_STATUS_SUCCESS) {
            ids[i] = driver->surfaces.Insert(surface);
            if (ids[i] == VA_INVALID_ID) {
                driver->backend->DestroySurface(VA_INVALID_ID, *surface);
                status = VA_STATUS_ERROR_ALLOCATION_FAILED;
            }
        }
        if (status != VA_STATUS_SUCCESS) {
            DestroySurfacesById(driver, ids, static_cast<int>(i));
            for (unsigned int j = 0; j < count; j++) {
                ids[j] = VA_INVALID_SURFACE;
            }
            return status;
        }
    }
    if (driver->capture.IsOpen()) {
        VkVaTraceRecord record;
        record.kind = VkVaTraceKind::Surfaces;
        record.rtFormat = rtFormat;
        record.fourcc = request.fourcc;
        record.width = width;
        record.height = height;
        record.ids.assign(ids, ids + count);
        driver->capture.Write(record);
    }
    return VA_STATUS_SUCCESS;
}

VAStatus CreateSurfaces(VADriverContextP ctx, int width, int height, int rtFormat, int count, VASurfaceID* ids) {
    if (width <= 0 || height <= 0 || count < 0) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return CreateSurfaces2(ctx, static_cast<unsigned int>(rtFormat), static_cast<unsigned int>(width),
                           static_cast<unsigned int>(height), ids, static_cast<unsigned int>(count), nullptr, 0);
}

VAStatus DestroySurfaces(VADriverContextP ctx, VASurfaceID* ids, int count) {
    return DestroySurfacesById(VkVaDriver::From(ctx), ids, count);
}

VAStatus CreateContext(VADriverContextP ctx, VAConfigID configId, int width, int height, int flags, VASurfaceID* targets,
                       int targetCount, VAContextID* id) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaConfig> config = driver->configs.Find(configId);
    if (!config) {
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }
    const VkVaProfileCaps& caps = *config->caps;
    // A processing context has no picture size of its own: each vaRenderPicture names its surfaces, whose
    // sizes are checked there. Chromium creates every processing context at 0x0.
    if (!IsVideoProc(config->entrypoint) &&
        (width < static_cast<int>(caps.minWidth) || height < static_cast<int>(caps.minHeight) ||
         width > static_cast<int>(caps.maxWidth) || height > static_cast<int>(caps.maxHeight))) {
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }
    auto context = std::make_shared<VkVaContext>();
    context->config = config;
    context->width = width;
    context->height = height;
    context->flags = flags;
    for (int i = 0; i < targetCount; i++) {
        if (!driver->surfaces.Find(targets[i])) {
            return VA_STATUS_ERROR_INVALID_SURFACE;
        }
        context->renderTargets.push_back(targets[i]);
    }
    VAStatus status = driver->backend->CreateContext(*context);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    *id = driver->contexts.Insert(context);
    if (*id == VA_INVALID_ID) {
        driver->backend->DestroyContext(VA_INVALID_ID, *context);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    if (driver->capture.IsOpen()) {
        VkVaTraceRecord record;
        record.kind = VkVaTraceKind::Context;
        record.id = *id;
        record.configId = configId;
        record.profile = config->profile;
        record.entrypoint = config->entrypoint;
        record.width = static_cast<uint32_t>(width);
        record.height = static_cast<uint32_t>(height);
        record.flags = flags;
        record.ids = context->renderTargets;
        driver->capture.Write(record);
    }
    return VA_STATUS_SUCCESS;
}

VAStatus DestroyContext(VADriverContextP ctx, VAContextID id) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaContext> context = driver->contexts.Remove(id);
    if (!context) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    {
        std::lock_guard<std::mutex> lock(context->mutex);
        context->picture = VkVaPicture();
        context->pictureOpen = false;
    }
    driver->backend->DestroyContext(id, *context);
    if (driver->capture.IsOpen()) {
        VkVaTraceRecord record;
        record.kind = VkVaTraceKind::DestroyContext;
        record.id = id;
        driver->capture.Write(record);
    }
    return VA_STATUS_SUCCESS;
}

VAStatus CreateBufferInternal(VkVaDriver* driver, VAContextID contextId, VABufferType type, unsigned int elementSize,
                              unsigned int count, const void* data, VABufferID* id, std::shared_ptr<VkVaBuffer>* out) {
    const uint64_t bytes = static_cast<uint64_t>(elementSize) * count;
    if (bytes > kMaxBufferBytes) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    auto buffer = std::make_shared<VkVaBuffer>();
    buffer->type = type;
    buffer->elementSize = elementSize;
    buffer->numElements = count;
    buffer->context = contextId;
    try {
        buffer->data.resize(static_cast<size_t>(bytes));
    } catch (const std::bad_alloc&) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    if (data && bytes) {
        memcpy(buffer->data.data(), data, static_cast<size_t>(bytes));
    }
    *id = driver->buffers.Insert(buffer);
    if (*id == VA_INVALID_ID) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    if (out) {
        *out = buffer;
    }
    return VA_STATUS_SUCCESS;
}

// An encode's coded buffer: its storage is the backend's, which the encode writes.
VAStatus CreateCodedBuffer(VkVaDriver* driver, VkVaContext& context, VAContextID contextId, unsigned int elementSize,
                           unsigned int count, VABufferID* id) {
    const uint64_t bytes = static_cast<uint64_t>(elementSize) * count;
    if (bytes == 0) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    if (bytes > kMaxBufferBytes) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    auto buffer = std::make_shared<VkVaBuffer>();
    buffer->type = VAEncCodedBufferType;
    buffer->elementSize = elementSize;
    buffer->numElements = count;
    buffer->context = contextId;
    VAStatus status = driver->backend->CreateCodedBuffer(context, *buffer);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    *id = driver->buffers.Insert(buffer);
    if (*id == VA_INVALID_ID) {
        driver->backend->DestroyCodedBuffer(VA_INVALID_ID, *buffer);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    if (driver->capture.IsOpen()) {
        VkVaTraceRecord record;
        record.kind = VkVaTraceKind::CodedBuffer;
        record.id = *id;
        record.contextId = contextId;
        record.size = static_cast<uint32_t>(bytes);
        driver->capture.Write(record);
    }
    return VA_STATUS_SUCCESS;
}

VAStatus CreateBuffer(VADriverContextP ctx, VAContextID contextId, VABufferType type, unsigned int elementSize, unsigned int count,
                      void* data, VABufferID* id) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaContext> context = driver->contexts.Find(contextId);
    if (!context) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (type == VAEncCodedBufferType) {
        return CreateCodedBuffer(driver, *context, contextId, elementSize, count, id);
    }
    return CreateBufferInternal(driver, contextId, type, elementSize, count, data, id, nullptr);
}

VAStatus BufferSetNumElements(VADriverContextP ctx, VABufferID id, unsigned int count) {
    std::shared_ptr<VkVaBuffer> buffer = VkVaDriver::From(ctx)->buffers.Find(id);
    if (!buffer) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (buffer->type == VAEncCodedBufferType) {
        // A coded buffer keeps the size it was created with.
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    if (static_cast<uint64_t>(count) * buffer->elementSize > buffer->data.size()) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    buffer->numElements = count;
    return VA_STATUS_SUCCESS;
}

VAStatus MapBuffer(VADriverContextP ctx, VABufferID id, void** data) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaBuffer> buffer = driver->buffers.Find(id);
    if (!buffer) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (buffer->type == VAEncCodedBufferType) {
        // The segment list of the encode that writes the buffer, once it has completed.
        const VAStatus status = driver->backend->MapCodedBuffer(*buffer, data);
        if (status == VA_STATUS_SUCCESS) {
            buffer->mapped = true;
        }
        return status;
    }
    if (buffer->derivedFrom != VA_INVALID_SURFACE) {
        // A derived image: the backend's host copy, holding the surface's picture. A map of a mapped
        // buffer, or of an image whose surface is gone, hands out the copy as it is.
        const std::shared_ptr<VkVaSurface> surface = buffer->derivedSurface.lock();
        if (!buffer->mapped && surface) {
            const VAStatus status = driver->backend->MapDerived(buffer->derivedFrom, *surface);
            if (status != VA_STATUS_SUCCESS) {
                return status;
            }
        }
        buffer->mapped = true;
        *data = buffer->derivedBytes;
        return VA_STATUS_SUCCESS;
    }
    buffer->mapped = true;
    *data = buffer->data.data();
    return VA_STATUS_SUCCESS;
}

// The unmap of a derived image's buffer: what the client wrote reaches the surface, if it still exists.
VAStatus UnmapDerived(VkVaDriver* driver, VkVaBuffer& buffer) {
    if (!buffer.mapped) {
        return VA_STATUS_SUCCESS;
    }
    buffer.mapped = false;
    const std::shared_ptr<VkVaSurface> surface = buffer.derivedSurface.lock();
    return surface ? driver->backend->UnmapDerived(buffer.derivedFrom, *surface) : VA_STATUS_SUCCESS;
}

VAStatus UnmapBuffer(VADriverContextP ctx, VABufferID id) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaBuffer> buffer = driver->buffers.Find(id);
    if (!buffer) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (buffer->derivedFrom != VA_INVALID_SURFACE) {
        return UnmapDerived(driver, *buffer);
    }
    buffer->mapped = false;
    if (buffer->type == VAEncCodedBufferType) {
        return driver->backend->UnmapCodedBuffer(*buffer);
    }
    return VA_STATUS_SUCCESS;
}

VAStatus DestroyBuffer(VADriverContextP ctx, VABufferID id) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaBuffer> buffer = driver->buffers.Remove(id);
    if (!buffer) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (buffer->type == VAEncCodedBufferType) {
        driver->backend->DestroyCodedBuffer(id, *buffer);
    }
    return VA_STATUS_SUCCESS;
}

// Only a coded buffer has an operation pending on it: the encode that writes it. FFmpeg calls this
// once with VA_INVALID_ID to learn whether the driver implements it, and then waits for each coded
// buffer here rather than for the input surface with vaSyncSurface.
VAStatus SyncBuffer(VADriverContextP ctx, VABufferID id, uint64_t timeoutNs) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaBuffer> buffer = driver->buffers.Find(id);
    if (!buffer) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    if (buffer->type != VAEncCodedBufferType) {
        return VA_STATUS_SUCCESS;
    }
    return driver->backend->SyncCodedBuffer(*buffer, timeoutNs);
}

VAStatus BeginPicture(VADriverContextP ctx, VAContextID contextId, VASurfaceID target) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaContext> context = driver->contexts.Find(contextId);
    if (!context) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    if (!driver->surfaces.Find(target)) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    std::lock_guard<std::mutex> lock(context->mutex);
    if (context->pictureOpen) {
        driver->Log(VkVaLogLevel::Warning, "vaBeginPicture: the previous picture of context 0x%x never ended\n", contextId);
    }
    context->picture = VkVaPicture();
    context->picture.target = target;
    context->pictureOpen = true;
    return VA_STATUS_SUCCESS;
}

// The most regions a ROI misc parameter may name.
constexpr uint32_t kMaxRoiRegions = 256;

// A ROI misc parameter (VAEncMiscParameterBufferROI) names its regions by a pointer into the client's
// memory. The contract the snapshot relies on: a client keeps the regions alive at least until
// vaRenderPicture, and may change them for its next picture. The picture takes a snapshot of such a
// buffer instead of the buffer:
// the client's misc header and structure with the regions appended after it, roi naming the copy, as one
// element of the whole size. The translator and a capture read the regions from the snapshot's bytes by
// offset; the client's buffer is unchanged. *snapshot stays null for any other buffer. A ROI that names
// regions with no pointer, or more than kMaxRoiRegions, is refused.
VAStatus RoiSnapshot(const VkVaBuffer& buffer, std::shared_ptr<VkVaBuffer>* snapshot) {
    const size_t header = sizeof(VAEncMiscParameterBuffer);
    const size_t regions = header + sizeof(VAEncMiscParameterBufferROI);
    if ((buffer.type != VAEncMiscParameterBufferType) || (buffer.Size() < regions) || (buffer.data.size() < regions)) {
        return VA_STATUS_SUCCESS;
    }
    // The type as its 32 bits: a client's value need not be a VAEncMiscParameterType.
    static_assert(sizeof(VAEncMiscParameterType) == sizeof(uint32_t), "a misc parameter's type is read as 32 bits");
    uint32_t type = 0;
    memcpy(&type, buffer.data.data(), sizeof(type));
    if (type != static_cast<uint32_t>(VAEncMiscParameterTypeROI)) {
        return VA_STATUS_SUCCESS;
    }
    VAEncMiscParameterBufferROI roi;
    memcpy(&roi, buffer.data.data() + header, sizeof(roi));
    if (roi.num_roi == 0) {
        return VA_STATUS_SUCCESS;
    }
    if ((roi.roi == nullptr) || (roi.num_roi > kMaxRoiRegions)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    auto copy = std::make_shared<VkVaBuffer>();
    copy->type = buffer.type;
    copy->context = buffer.context;
    const size_t bytes = static_cast<size_t>(roi.num_roi) * sizeof(VAEncROI);
    try {
        copy->data.resize(regions + bytes);
    } catch (const std::bad_alloc&) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    memcpy(copy->data.data(), buffer.data.data(), regions);
    memcpy(copy->data.data() + regions, roi.roi, bytes);
    roi.roi = reinterpret_cast<VAEncROI*>(copy->data.data() + regions);
    memcpy(copy->data.data() + header, &roi, sizeof(roi));
    copy->elementSize = static_cast<uint32_t>(copy->data.size());
    copy->numElements = 1;
    *snapshot = std::move(copy);
    return VA_STATUS_SUCCESS;
}

// The most bytes an AV1 segment map may hold: one segment id per 8x8 block, the smallest VA names
// (seg_id_block_size), of an 8192x8192 picture.
constexpr uint32_t kMaxSegmentMapBytes = (8192 / 8) * (8192 / 8);

// An AV1 segment map (VAEncMacroblockMapBufferType in an AV1 context, VAEncSegMapBufferAV1) names its map
// by a pointer into the client's memory, under the contract of a ROI's regions: a client keeps the map
// alive at least until vaRenderPicture, and may change it for its next picture (Chromium keeps one map for
// its encoder and rewrites it each frame). The picture takes a snapshot of such a buffer instead of the
// buffer: the map's size, then the map from kSegmentMapSnapshotHeaderBytes on (VkVaObjects.h), as one element
// of the whole size. *snapshot stays null for any other buffer, and for a map of no bytes. A map with no
// pointer, or of more than kMaxSegmentMapBytes, is refused.
VAStatus SegmentMapSnapshot(const VkVaContext& context, const VkVaBuffer& buffer, std::shared_ptr<VkVaBuffer>* snapshot) {
    const VAProfile profile = context.config ? context.config->profile : VAProfileNone;
    if ((buffer.type != VAEncMacroblockMapBufferType) || ((profile != VAProfileAV1Profile0) && (profile != VAProfileAV1Profile1)) ||
        (buffer.Size() < sizeof(VAEncSegMapBufferAV1)) || (buffer.data.size() < sizeof(VAEncSegMapBufferAV1))) {
        return VA_STATUS_SUCCESS;
    }
    VAEncSegMapBufferAV1 map;
    memcpy(&map, buffer.data.data(), sizeof(map));
    if (map.segmentMapDataSize == 0) {
        return VA_STATUS_SUCCESS;
    }
    if ((map.pSegmentMap == nullptr) || (map.segmentMapDataSize > kMaxSegmentMapBytes)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    auto copy = std::make_shared<VkVaBuffer>();
    copy->type = buffer.type;
    copy->context = buffer.context;
    try {
        copy->data.assign(kSegmentMapSnapshotHeaderBytes + map.segmentMapDataSize, 0);
    } catch (const std::bad_alloc&) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    memcpy(copy->data.data(), &map.segmentMapDataSize, sizeof(map.segmentMapDataSize));
    memcpy(copy->data.data() + kSegmentMapSnapshotHeaderBytes, map.pSegmentMap, map.segmentMapDataSize);
    copy->elementSize = static_cast<uint32_t>(copy->data.size());
    copy->numElements = 1;
    *snapshot = std::move(copy);
    return VA_STATUS_SUCCESS;
}

VAStatus RenderPicture(VADriverContextP ctx, VAContextID contextId, VABufferID* ids, int count) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaContext> context = driver->contexts.Find(contextId);
    if (!context) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    std::lock_guard<std::mutex> lock(context->mutex);
    if (!context->pictureOpen) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    for (int i = 0; i < count; i++) {
        std::shared_ptr<VkVaBuffer> buffer = driver->buffers.Find(ids[i]);
        if (!buffer) {
            return VA_STATUS_ERROR_INVALID_BUFFER;
        }
        std::shared_ptr<VkVaBuffer> snapshot;
        VAStatus status = VA_STATUS_SUCCESS;
        if (context->config && IsVideoProc(context->config->entrypoint)) {
            status = VkVaProcPipelineSnapshot(*buffer, &snapshot);
        } else {
            status = RoiSnapshot(*buffer, &snapshot);
            if ((status == VA_STATUS_SUCCESS) && !snapshot) {
                status = SegmentMapSnapshot(*context, *buffer, &snapshot);
            }
        }
        if (status != VA_STATUS_SUCCESS) {
            return status;
        }
        context->picture.bufferIds.push_back(ids[i]);
        context->picture.buffers.push_back(snapshot ? std::move(snapshot) : std::move(buffer));
    }
    return VA_STATUS_SUCCESS;
}

VAStatus EndPicture(VADriverContextP ctx, VAContextID contextId) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaContext> context = driver->contexts.Find(contextId);
    if (!context) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    std::lock_guard<std::mutex> lock(context->mutex);
    if (!context->pictureOpen) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    if (driver->capture.IsOpen()) {
        VkVaTraceRecord record;
        record.kind = VkVaTraceKind::Picture;
        record.id = contextId;
        record.target = context->picture.target;
        record.pictureIndex = static_cast<uint32_t>(context->pictureCount);
        for (size_t i = 0; i < context->picture.buffers.size(); i++) {
            const VkVaBuffer& buffer = *context->picture.buffers[i];
            VkVaTraceBuffer traced;
            traced.id = context->picture.bufferIds[i];
            traced.type = buffer.type;
            traced.elementSize = buffer.elementSize;
            traced.numElements = buffer.numElements;
            traced.bytes.assign(buffer.data.begin(), buffer.data.begin() + buffer.Size());
            record.buffers.push_back(std::move(traced));
        }
        driver->capture.Write(record);
    }
    const VAStatus status = driver->backend->EndPicture(*context, context->picture);
    context->picture = VkVaPicture();
    context->pictureOpen = false;
    context->pictureCount++;
    return status;
}

VAStatus SyncSurface2(VADriverContextP ctx, VASurfaceID id, uint64_t timeoutNs) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaSurface> surface = driver->surfaces.Find(id);
    if (!surface) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    return driver->backend->SyncSurface(id, *surface, timeoutNs);
}

VAStatus SyncSurface(VADriverContextP ctx, VASurfaceID id) { return SyncSurface2(ctx, id, VA_TIMEOUT_INFINITE); }

VAStatus QuerySurfaceStatus(VADriverContextP ctx, VASurfaceID id, VASurfaceStatus* status) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaSurface> surface = driver->surfaces.Find(id);
    if (!surface) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    return driver->backend->QuerySurfaceStatus(id, *surface, status);
}

VAStatus QuerySurfaceError(VADriverContextP ctx, VASurfaceID id, VAStatus errorStatus, void** errorInfo) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaSurface> surface = driver->surfaces.Find(id);
    if (!surface) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (!errorInfo) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return driver->backend->QuerySurfaceError(id, *surface, errorStatus, errorInfo);
}

VAStatus ExportSurfaceHandle(VADriverContextP ctx, VASurfaceID id, uint32_t memoryType, uint32_t flags, void* descriptor) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaSurface> surface = driver->surfaces.Find(id);
    if (!surface) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    if (!descriptor) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return driver->backend->ExportSurface(id, *surface, memoryType, flags, descriptor);
}

// A rectangle of width x height at (x, y) lies in an area of areaWidth x areaHeight.
bool RectangleInside(int x, int y, uint32_t width, uint32_t height, uint32_t areaWidth, uint32_t areaHeight) {
    return x >= 0 && y >= 0 && width > 0 && height > 0 && static_cast<uint64_t>(x) + width <= areaWidth &&
           static_cast<uint64_t>(y) + height <= areaHeight;
}

VAStatus GetImage(VADriverContextP ctx, VASurfaceID surfaceId, int x, int y, unsigned int width, unsigned int height,
                  VAImageID imageId) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaSurface> surface = driver->surfaces.Find(surfaceId);
    if (!surface) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    std::shared_ptr<VkVaImage> image = driver->images.Find(imageId);
    // A derived image is the surface's own picture, not a copy the client owns.
    if (!image || (image->buffer->derivedFrom != VA_INVALID_SURFACE)) {
        return VA_STATUS_ERROR_INVALID_IMAGE;
    }
    if (!RectangleInside(x, y, width, height, surface->width, surface->height) ||
        !RectangleInside(0, 0, width, height, image->image.width, image->image.height)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return driver->backend->GetImage(surfaceId, *surface, x, y, width, height, *image);
}

VAStatus PutImage(VADriverContextP ctx, VASurfaceID surfaceId, VAImageID imageId, int srcX, int srcY, unsigned int srcWidth,
                  unsigned int srcHeight, int dstX, int dstY, unsigned int dstWidth, unsigned int dstHeight) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaSurface> surface = driver->surfaces.Find(surfaceId);
    if (!surface) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    std::shared_ptr<VkVaImage> image = driver->images.Find(imageId);
    if (!image || (image->buffer->derivedFrom != VA_INVALID_SURFACE)) {
        return VA_STATUS_ERROR_INVALID_IMAGE;
    }
    // A copy, not a scaler: scaling is video processing (vaCreateContext with VAEntrypointVideoProc).
    if (srcWidth != dstWidth || srcHeight != dstHeight) {
        return VA_STATUS_ERROR_UNIMPLEMENTED;
    }
    if (!RectangleInside(srcX, srcY, srcWidth, srcHeight, image->image.width, image->image.height) ||
        !RectangleInside(dstX, dstY, dstWidth, dstHeight, surface->width, surface->height)) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    return driver->backend->PutImage(surfaceId, *surface, *image, srcX, srcY, srcWidth, srcHeight, dstX, dstY);
}

VAStatus QuerySurfaceAttributes(VADriverContextP ctx, VAConfigID configId, VASurfaceAttrib* attributes, unsigned int* count) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaConfig> config = driver->configs.Find(configId);
    if (!config) {
        return VA_STATUS_ERROR_INVALID_CONFIG;
    }
    const VkVaProfileCaps& caps = *config->caps;
    std::vector<VASurfaceAttrib> list;
    auto add = [&list](VASurfaceAttribType type, uint32_t flags, int32_t value) {
        VASurfaceAttrib attribute = {};
        attribute.type = type;
        attribute.flags = flags;
        attribute.value.type = VAGenericValueTypeInteger;
        attribute.value.value.i = value;
        list.push_back(attribute);
    };
    for (const auto& [format, fourcc] : caps.fourccs) {
        if (format & caps.rtFormats) {
            add(VASurfaceAttribPixelFormat, VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE, static_cast<int32_t>(fourcc));
        }
    }
    add(VASurfaceAttribMinWidth, VA_SURFACE_ATTRIB_GETTABLE, static_cast<int32_t>(caps.minWidth));
    add(VASurfaceAttribMinHeight, VA_SURFACE_ATTRIB_GETTABLE, static_cast<int32_t>(caps.minHeight));
    add(VASurfaceAttribMaxWidth, VA_SURFACE_ATTRIB_GETTABLE, static_cast<int32_t>(caps.maxWidth));
    add(VASurfaceAttribMaxHeight, VA_SURFACE_ATTRIB_GETTABLE, static_cast<int32_t>(caps.maxHeight));
    const uint32_t memoryTypes = driver->backend->SurfaceMemoryTypes(caps, config->rtFormat);
    add(VASurfaceAttribMemoryType, VA_SURFACE_ATTRIB_GETTABLE | VA_SURFACE_ATTRIB_SETTABLE, static_cast<int32_t>(memoryTypes));
    if (memoryTypes & ~static_cast<uint32_t>(VA_SURFACE_ATTRIB_MEM_TYPE_VA)) {
        VASurfaceAttrib descriptor = {};
        descriptor.type = VASurfaceAttribExternalBufferDescriptor;
        descriptor.flags = VA_SURFACE_ATTRIB_SETTABLE;
        descriptor.value.type = VAGenericValueTypePointer;
        list.push_back(descriptor);
    }
    if (!attributes) {
        *count = static_cast<unsigned int>(list.size());
        return VA_STATUS_SUCCESS;
    }
    if (*count < list.size()) {
        *count = static_cast<unsigned int>(list.size());
        return VA_STATUS_ERROR_MAX_NUM_EXCEEDED;
    }
    std::copy(list.begin(), list.end(), attributes);
    *count = static_cast<unsigned int>(list.size());
    return VA_STATUS_SUCCESS;
}

VAStatus QueryImageFormats(VADriverContextP ctx, VAImageFormat* formats, int* count) {
    const VkVaCapabilities& caps = VkVaDriver::From(ctx)->backend->Capabilities();
    const int n = std::min(static_cast<int>(caps.imageFormats.size()), ctx->max_image_formats);
    std::copy(caps.imageFormats.begin(), caps.imageFormats.begin() + n, formats);
    *count = n;
    return VA_STATUS_SUCCESS;
}

VAStatus CreateImage(VADriverContextP ctx, VAImageFormat* format, int width, int height, VAImage* out) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    const ImageLayout* layout = format ? FindImageLayout(format->fourcc) : nullptr;
    if (!layout) {
        return VA_STATUS_ERROR_INVALID_IMAGE_FORMAT;
    }
    if (width <= 0 || height <= 0 || static_cast<uint32_t>(width) > driver->backend->Capabilities().maxSurfaceWidth ||
        static_cast<uint32_t>(height) > driver->backend->Capabilities().maxSurfaceHeight) {
        return VA_STATUS_ERROR_RESOLUTION_NOT_SUPPORTED;
    }
    auto image = std::make_shared<VkVaImage>();
    VAImage& va = image->image;
    va.format = *format;
    va.width = static_cast<uint16_t>(width);
    va.height = static_cast<uint16_t>(height);
    va.num_planes = layout->planes;
    // Each row 64-byte aligned. Packed pixels: one plane. 4:2:0: the luma rows, then the interleaved
    // chroma rows (two planes) or the rows of each chroma plane, half the width (three planes).
    const uint32_t pitch = (static_cast<uint32_t>(width) * layout->bytesPerSample + 63) & ~63u;
    const uint32_t lumaRows = static_cast<uint32_t>(height);
    const uint32_t chromaRows = (static_cast<uint32_t>(height) + 1) / 2;
    va.pitches[0] = pitch;
    va.offsets[0] = 0;
    va.offsets[1] = pitch * lumaRows;
    if (layout->planes == 1) {
        va.offsets[1] = 0;
        va.data_size = pitch * lumaRows;
    } else if (layout->planes == 2) {
        va.pitches[1] = pitch;
        va.data_size = pitch * (lumaRows + chromaRows);
    } else {
        const uint32_t chromaPitch = ((static_cast<uint32_t>(width) + 1) / 2 * layout->bytesPerSample + 63) & ~63u;
        va.pitches[1] = chromaPitch;
        va.pitches[2] = chromaPitch;
        va.offsets[2] = va.offsets[1] + chromaPitch * chromaRows;
        va.data_size = va.offsets[2] + chromaPitch * chromaRows;
    }
    std::shared_ptr<VkVaBuffer> buffer;
    VAStatus status = CreateBufferInternal(driver, VA_INVALID_ID, VAImageBufferType, va.data_size, 1, nullptr, &va.buf, &buffer);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    image->buffer = buffer;
    va.image_id = driver->images.Insert(image);
    if (va.image_id == VA_INVALID_ID) {
        driver->buffers.Remove(va.buf);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    *out = va;
    return VA_STATUS_SUCCESS;
}

VAStatus DestroyImage(VADriverContextP ctx, VAImageID id) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    std::shared_ptr<VkVaImage> image = driver->images.Remove(id);
    if (!image) {
        return VA_STATUS_ERROR_INVALID_IMAGE;
    }
    // A derived image destroyed while mapped: what the client wrote still reaches the surface.
    VAStatus status = VA_STATUS_SUCCESS;
    if (image->buffer->derivedFrom != VA_INVALID_SURFACE) {
        status = UnmapDerived(driver, *image->buffer);
    }
    driver->buffers.Remove(image->image.buf);
    return status;
}

// VULKAN_VA_DERIVE=0 refuses vaDeriveImage, so clients take vaCreateImage with vaGetImage and vaPutImage.
bool DeriveEnabled() {
    const char* value = getenv("VULKAN_VA_DERIVE");
    return !value || (strcmp(value, "0") != 0);
}

VAStatus DeriveImage(VADriverContextP ctx, VASurfaceID surfaceId, VAImage* out) {
    VkVaDriver* driver = VkVaDriver::From(ctx);
    static const bool enabled = DeriveEnabled();
    if (!enabled) {
        return VA_STATUS_ERROR_OPERATION_FAILED;
    }
    std::shared_ptr<VkVaSurface> surface = driver->surfaces.Find(surfaceId);
    if (!surface) {
        return VA_STATUS_ERROR_INVALID_SURFACE;
    }
    auto image = std::make_shared<VkVaImage>();
    auto buffer = std::make_shared<VkVaBuffer>();
    VAStatus status =
        driver->backend->DeriveImage(surfaceId, *surface, &image->image, &buffer->derivedBytes, &buffer->derivedHolder);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    buffer->type = VAImageBufferType;
    buffer->elementSize = image->image.data_size;
    buffer->numElements = 1;
    buffer->derivedFrom = surfaceId;
    buffer->derivedSurface = surface;
    VAImage& va = image->image;
    va.buf = driver->buffers.Insert(buffer);
    if (va.buf == VA_INVALID_ID) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    image->buffer = buffer;
    va.image_id = driver->images.Insert(image);
    if (va.image_id == VA_INVALID_ID) {
        driver->buffers.Remove(va.buf);
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    *out = va;
    return VA_STATUS_SUCCESS;
}

VAStatus QuerySubpictureFormats(VADriverContextP, VAImageFormat*, unsigned int* flags, unsigned int* count) {
    if (flags) {
        *flags = 0;
    }
    *count = 0;
    return VA_STATUS_SUCCESS;
}

VAStatus QueryDisplayAttributes(VADriverContextP, VADisplayAttribute*, int* count) {
    *count = 0;
    return VA_STATUS_SUCCESS;
}

// The driver has no display attributes (max_display_attributes is 0): getting or setting one is unimplemented.
VAStatus GetDisplayAttributes(VADriverContextP, VADisplayAttribute*, int) { return VA_STATUS_ERROR_UNIMPLEMENTED; }

VAStatus SetDisplayAttributes(VADriverContextP, VADisplayAttribute*, int) { return VA_STATUS_ERROR_UNIMPLEMENTED; }

VAStatus BufferInfo(VADriverContextP ctx, VABufferID id, VABufferType* type, unsigned int* size, unsigned int* count) {
    std::shared_ptr<VkVaBuffer> buffer = VkVaDriver::From(ctx)->buffers.Find(id);
    if (!buffer) {
        return VA_STATUS_ERROR_INVALID_BUFFER;
    }
    *type = buffer->type;
    *size = buffer->elementSize;
    *count = buffer->numElements;
    return VA_STATUS_SUCCESS;
}

// The processing context id names, or a status: an id that names no context, or a context of another
// entry point, is an invalid context.
VAStatus FindProcContext(VADriverContextP ctx, VAContextID id, std::shared_ptr<VkVaContext>* context) {
    *context = VkVaDriver::From(ctx)->contexts.Find(id);
    if (!*context || !(*context)->config || !IsVideoProc((*context)->config->entrypoint)) {
        return VA_STATUS_ERROR_INVALID_CONTEXT;
    }
    return VA_STATUS_SUCCESS;
}

// The pipeline has no filters (VkVaVideoProc.h).
VAStatus QueryVideoProcFilters(VADriverContextP ctx, VAContextID id, VAProcFilterType*, unsigned int* count) {
    std::shared_ptr<VkVaContext> context;
    const VAStatus status = FindProcContext(ctx, id, &context);
    if ((status != VA_STATUS_SUCCESS) || (count == nullptr)) {
        return (status != VA_STATUS_SUCCESS) ? status : VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    *count = 0;
    return VA_STATUS_SUCCESS;
}

VAStatus QueryVideoProcFilterCaps(VADriverContextP ctx, VAContextID id, VAProcFilterType, void*, unsigned int* count) {
    std::shared_ptr<VkVaContext> context;
    const VAStatus status = FindProcContext(ctx, id, &context);
    if (status != VA_STATUS_SUCCESS) {
        return status;
    }
    if (count != nullptr) {
        *count = 0;
    }
    return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
}

VAStatus QueryVideoProcPipelineCaps(VADriverContextP ctx, VAContextID id, VABufferID*, unsigned int filterCount,
                                    VAProcPipelineCaps* pipelineCaps) {
    std::shared_ptr<VkVaContext> context;
    const VAStatus status = FindProcContext(ctx, id, &context);
    if ((status != VA_STATUS_SUCCESS) || (pipelineCaps == nullptr)) {
        return (status != VA_STATUS_SUCCESS) ? status : VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    // No filter buffer can name a filter the driver has.
    if (filterCount != 0) {
        return VA_STATUS_ERROR_UNSUPPORTED_FILTER;
    }
    VkVaFillProcPipelineCaps(*context->config->caps, pipelineCaps);
    return VA_STATUS_SUCCESS;
}

// The entry points no backend implements yet. Each returns VA_STATUS_ERROR_UNIMPLEMENTED.
template <typename... Args>
VAStatus Unimplemented(VADriverContextP, Args...) {
    return VA_STATUS_ERROR_UNIMPLEMENTED;
}

void FillVtable(VADriverVTable* vtable) {
    vtable->vaTerminate = Terminate;
    vtable->vaQueryConfigProfiles = QueryConfigProfiles;
    vtable->vaQueryConfigEntrypoints = QueryConfigEntrypoints;
    vtable->vaGetConfigAttributes = GetConfigAttributes;
    vtable->vaCreateConfig = CreateConfig;
    vtable->vaDestroyConfig = DestroyConfig;
    vtable->vaQueryConfigAttributes = QueryConfigAttributes;
    vtable->vaCreateSurfaces = CreateSurfaces;
    vtable->vaDestroySurfaces = DestroySurfaces;
    vtable->vaCreateContext = CreateContext;
    vtable->vaDestroyContext = DestroyContext;
    vtable->vaCreateBuffer = CreateBuffer;
    vtable->vaBufferSetNumElements = BufferSetNumElements;
    vtable->vaMapBuffer = MapBuffer;
    vtable->vaUnmapBuffer = UnmapBuffer;
    vtable->vaDestroyBuffer = DestroyBuffer;
    vtable->vaBeginPicture = BeginPicture;
    vtable->vaRenderPicture = RenderPicture;
    vtable->vaEndPicture = EndPicture;
    vtable->vaSyncSurface = SyncSurface;
    vtable->vaQuerySurfaceStatus = QuerySurfaceStatus;
    vtable->vaQuerySurfaceError = QuerySurfaceError;
    vtable->vaPutSurface = Unimplemented<VASurfaceID, void*, short, short, unsigned short, unsigned short, short, short,
                                         unsigned short, unsigned short, VARectangle*, unsigned int, unsigned int>;
    vtable->vaQueryImageFormats = QueryImageFormats;
    vtable->vaCreateImage = CreateImage;
    vtable->vaDeriveImage = DeriveImage;
    vtable->vaDestroyImage = DestroyImage;
    vtable->vaSetImagePalette = Unimplemented<VAImageID, unsigned char*>;
    vtable->vaGetImage = GetImage;
    vtable->vaPutImage = PutImage;
    vtable->vaQuerySubpictureFormats = QuerySubpictureFormats;
    vtable->vaCreateSubpicture = Unimplemented<VAImageID, VASubpictureID*>;
    vtable->vaDestroySubpicture = Unimplemented<VASubpictureID>;
    vtable->vaSetSubpictureImage = Unimplemented<VASubpictureID, VAImageID>;
    vtable->vaSetSubpictureChromakey = Unimplemented<VASubpictureID, unsigned int, unsigned int, unsigned int>;
    vtable->vaSetSubpictureGlobalAlpha = Unimplemented<VASubpictureID, float>;
    vtable->vaAssociateSubpicture = Unimplemented<VASubpictureID, VASurfaceID*, int, short, short, unsigned short, unsigned short,
                                                  short, short, unsigned short, unsigned short, unsigned int>;
    vtable->vaDeassociateSubpicture = Unimplemented<VASubpictureID, VASurfaceID*, int>;
    vtable->vaQueryDisplayAttributes = QueryDisplayAttributes;
    vtable->vaGetDisplayAttributes = GetDisplayAttributes;
    vtable->vaSetDisplayAttributes = SetDisplayAttributes;
    vtable->vaBufferInfo = BufferInfo;
    vtable->vaLockSurface = Unimplemented<VASurfaceID, unsigned int*, unsigned int*, unsigned int*, unsigned int*, unsigned int*,
                                          unsigned int*, unsigned int*, unsigned int*, void**>;
    vtable->vaUnlockSurface = Unimplemented<VASurfaceID>;
    vtable->vaGetSurfaceAttributes = Unimplemented<VAConfigID, VASurfaceAttrib*, unsigned int>;
    vtable->vaCreateSurfaces2 = CreateSurfaces2;
    vtable->vaQuerySurfaceAttributes = QuerySurfaceAttributes;
    vtable->vaAcquireBufferHandle = Unimplemented<VABufferID, VABufferInfo*>;
    vtable->vaReleaseBufferHandle = Unimplemented<VABufferID>;
    vtable->vaCreateMFContext = Unimplemented<VAMFContextID*>;
    vtable->vaMFAddContext = Unimplemented<VAMFContextID, VAContextID>;
    vtable->vaMFReleaseContext = Unimplemented<VAMFContextID, VAContextID>;
    vtable->vaMFSubmit = Unimplemented<VAMFContextID, VAContextID*, int>;
    vtable->vaCreateBuffer2 =
        Unimplemented<VAContextID, VABufferType, unsigned int, unsigned int, unsigned int*, unsigned int*, VABufferID*>;
    vtable->vaQueryProcessingRate = Unimplemented<VAConfigID, VAProcessingRateParameter*, unsigned int*>;
    vtable->vaExportSurfaceHandle = ExportSurfaceHandle;
    vtable->vaSyncSurface2 = SyncSurface2;
    vtable->vaSyncBuffer = SyncBuffer;
    vtable->vaCopy = Unimplemented<VACopyObject*, VACopyObject*, VACopyOption>;
}

}  // namespace

VkVaDriver::VkVaDriver(VADriverContextP context, std::unique_ptr<VkVaBackend> deviceBackend)
    : ctx(context), backend(std::move(deviceBackend)), m_logLevel(LogLevelFromEnvironment()) {
    backend->driver = this;
}

VkVaDriver::~VkVaDriver() {
    // vaTerminate: the backend releases what each context, coded buffer and surface holds, contexts
    // first, so that no encode still writes a coded buffer it releases.
    for (auto& [id, context] : contexts.Snapshot()) {
        contexts.Remove(id);
        backend->DestroyContext(id, *context);
    }
    for (auto& [id, buffer] : buffers.Snapshot()) {
        if (buffer->type == VAEncCodedBufferType) {
            buffers.Remove(id);
            backend->DestroyCodedBuffer(id, *buffer);
        }
    }
    for (auto& [id, surface] : surfaces.Snapshot()) {
        surfaces.Remove(id);
        backend->DestroySurface(id, *surface);
    }
}

void VkVaDriver::Log(VkVaLogLevel level, const char* format, ...) {
    if (level > m_logLevel) {
        return;
    }
    char message[1024];
    va_list args;
    va_start(args, format);
    vsnprintf(message, sizeof(message), format, args);
    va_end(args);
    auto callback = (level == VkVaLogLevel::Error) ? ctx->error_callback : ctx->info_callback;
    if (callback) {
        callback(ctx, message);
    } else {
        fprintf(stderr, "vulkan_drv_video: %s", message);
    }
}

VAStatus VkVaDriver::Initialize(VADriverContextP ctx, std::unique_ptr<VkVaBackend> backend) {
    if (!ctx || !ctx->vtable || !backend) {
        return VA_STATUS_ERROR_INVALID_PARAMETER;
    }
    VkVaDriver* driver = new (std::nothrow) VkVaDriver(ctx, std::move(backend));
    if (!driver) {
        return VA_STATUS_ERROR_ALLOCATION_FAILED;
    }
    const VkVaCapabilities& caps = driver->backend->Capabilities();

    int profiles = 0;
    int entrypoints = 1;
    for (size_t i = 0; i < caps.configs.size(); i++) {
        bool first = true;
        int perProfile = 0;
        for (size_t j = 0; j < caps.configs.size(); j++) {
            if (caps.configs[j].profile == caps.configs[i].profile) {
                first = first && (j >= i);
                perProfile++;
            }
        }
        profiles += first ? 1 : 0;
        entrypoints = std::max(entrypoints, perProfile);
    }

    ctx->pDriverData = driver;
    ctx->version_major = VA_MAJOR_VERSION;
    ctx->version_minor = VA_MINOR_VERSION;
    // libva refuses a driver that leaves any of these at zero, and applications size their query
    // arrays from them.
    ctx->max_profiles = std::max(profiles, 1);
    ctx->max_entrypoints = entrypoints;
    ctx->max_attributes = kMaxAttributes;
    ctx->max_image_formats = std::max(static_cast<int>(caps.imageFormats.size()), 1);
    ctx->max_subpic_formats = 1;
    ctx->max_display_attributes = 0;
    ctx->str_vendor = caps.vendor.c_str();
    FillVtable(ctx->vtable);
    // libva allocates the processing vtable; a driver context without one has no processing queries.
    if (ctx->vtable_vpp != nullptr) {
        ctx->vtable_vpp->version = VA_DRIVER_VTABLE_VPP_VERSION;
        ctx->vtable_vpp->vaQueryVideoProcFilters = QueryVideoProcFilters;
        ctx->vtable_vpp->vaQueryVideoProcFilterCaps = QueryVideoProcFilterCaps;
        ctx->vtable_vpp->vaQueryVideoProcPipelineCaps = QueryVideoProcPipelineCaps;
    }

    if (const char* directory = getenv("VULKAN_VA_CAPTURE_DIR")) {
        const std::string path = std::string(directory) + "/vkva-" + std::to_string(getpid()) + "-" +
                                 std::to_string(g_captureCount.fetch_add(1)) + ".vkvatrace";
        if (driver->capture.Open(path)) {
            VkVaTraceRecord comment;
            comment.kind = VkVaTraceKind::Comment;
            comment.text = "process " + ProcessName() + "; driver " + caps.vendor + "; VA-API headers " +
                           std::to_string(VA_MAJOR_VERSION) + "." + std::to_string(VA_MINOR_VERSION);
            driver->capture.Write(comment);
            driver->Log(VkVaLogLevel::Info, "capturing to %s\n", path.c_str());
        } else {
            driver->Log(VkVaLogLevel::Error, "cannot create the capture %s\n", path.c_str());
        }
    }
    return VA_STATUS_SUCCESS;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
