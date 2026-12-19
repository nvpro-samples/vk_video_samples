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
 * vkva-core-attrib-test: the VA core with attribute lists whose enum fields hold values no enumerator names,
 * through the capture driver's entry points (VkVaCaptureDriver.cpp, built into the test), with no libva and
 * no device. The core reads such a field as its 32 bits, so under UBSan (scripts/run_ctest_sanitizers.sh) the
 * test also shows that no such value is loaded as its enum.
 *   1. vaGetConfigAttributes answers VA_ATTRIB_NOT_SUPPORTED for an attribute type of 255.
 *   2. vaCreateConfig takes an attribute type of 255 with the value VA_ATTRIB_NOT_SUPPORTED, and refuses it
 *      with any other value (VA_STATUS_ERROR_INVALID_VALUE).
 *   3. vaCreateSurfaces2 ignores a settable surface attribute of type 255, and refuses a pixel format whose
 *      value type is 255 (VA_STATUS_ERROR_INVALID_IMAGE_FORMAT).
 */

#if VA_API_SUPPORT

#include <va/va.h>
#include <va/va_backend.h>

#include "va_vulkan.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

extern "C" VAStatus __vaDriverInit_1_0(VADriverContextP ctx);

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what.c_str());
        g_failures++;
    }
}

// Writes the 32 bits of value into an enum field, as a client's memory can hold them: a value no enumerator
// names cannot be assigned through the enum type.
template <typename Enum>
void SetBits(Enum* field, uint32_t value) {
    static_assert(sizeof(Enum) == sizeof(value), "a VA enum is 32 bits");
    memcpy(field, &value, sizeof(value));
}

// The 32 bits of an enum field as a client wrote them.
template <typename Enum>
uint32_t ClientEnum(const Enum& field) {
    uint32_t value = 0;
    memcpy(&value, &field, sizeof(value));
    return value;
}

}  // namespace

int main() {
    VADriverContext ctx = {};
    VADriverVTable vtable = {};
    ctx.vtable = &vtable;
    if (__vaDriverInit_1_0(&ctx) != VA_STATUS_SUCCESS) {
        fprintf(stderr, "the capture driver did not initialize\n");
        return 2;
    }

    // 1. A query of an attribute type no enumerator names.
    VAConfigAttrib query = {};
    SetBits(&query.type, 255);
    Check(vtable.vaGetConfigAttributes(&ctx, VAProfileH264Main, VAEntrypointVLD, &query, 1) == VA_STATUS_SUCCESS,
          "1: vaGetConfigAttributes with attribute type 255");
    Check(query.value == VA_ATTRIB_NOT_SUPPORTED, "1: attribute type 255 is not supported");

    // 2. A configuration naming that attribute type.
    VAConfigAttrib unnamed = {};
    SetBits(&unnamed.type, 255);
    unnamed.value = VA_ATTRIB_NOT_SUPPORTED;
    VAConfigID config = VA_INVALID_ID;
    Check(vtable.vaCreateConfig(&ctx, VAProfileH264Main, VAEntrypointVLD, &unnamed, 1, &config) == VA_STATUS_SUCCESS,
          "2: attribute type 255 with VA_ATTRIB_NOT_SUPPORTED is taken");
    if (config != VA_INVALID_ID) {
        vtable.vaDestroyConfig(&ctx, config);
    }
    unnamed.value = 1;
    config = VA_INVALID_ID;
    Check(vtable.vaCreateConfig(&ctx, VAProfileH264Main, VAEntrypointVLD, &unnamed, 1, &config) == VA_STATUS_ERROR_INVALID_VALUE,
          "2: attribute type 255 with a value is refused");

    // 3. The driver's shared-surface sync attribute (va_vulkan.h) where the backend reports no modes: the
    // capture backend decodes nothing, so a client that queries first sees no support and the attribute is
    // refused. A driver built without the attribute (VKVA_SHARED_SURFACE_SYNC off) does not know its type
    // and answers the same.
    VAConfigAttrib sync = {};
    SetBits(&sync.type, VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC);
    Check(vtable.vaGetConfigAttributes(&ctx, VAProfileH264Main, VAEntrypointVLD, &sync, 1) == VA_STATUS_SUCCESS,
          "3: vaGetConfigAttributes of the shared-surface sync attribute");
    Check(sync.value == VA_ATTRIB_NOT_SUPPORTED, "3: a backend with no modes reports none");
    sync.value = VKVA_SHARED_SURFACE_SYNC_CLIENT;
    config = VA_INVALID_ID;
    Check(vtable.vaCreateConfig(&ctx, VAProfileH264Main, VAEntrypointVLD, &sync, 1, &config) == VA_STATUS_ERROR_INVALID_VALUE,
          "3: a mode the backend does not report is refused");

    // 4. Surface attributes: an unnamed type, and a pixel format with an unnamed value type.
    VASurfaceAttrib attribute = {};
    SetBits(&attribute.type, 255);
    attribute.flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribute.value.type = VAGenericValueTypeInteger;
    attribute.value.value.i = 0;
    VASurfaceID surface = VA_INVALID_SURFACE;
    Check(vtable.vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 352, 288, &surface, 1, &attribute, 1) == VA_STATUS_SUCCESS,
          "4: a surface attribute of type 255 is ignored");
    if (surface != VA_INVALID_SURFACE) {
        vtable.vaDestroySurfaces(&ctx, &surface, 1);
    }
    attribute.type = VASurfaceAttribPixelFormat;
    SetBits(&attribute.value.type, 255);
    attribute.value.value.i = static_cast<int32_t>(VA_FOURCC_NV12);
    surface = VA_INVALID_SURFACE;
    Check(vtable.vaCreateSurfaces2(&ctx, VA_RT_FORMAT_YUV420, 352, 288, &surface, 1, &attribute, 1) ==
              VA_STATUS_ERROR_INVALID_IMAGE_FORMAT,
          "4: a pixel format whose value type is 255 is refused");

#if VKVA_ENCODE_SYNC
    // 5. The encode-sync attribute (va_vulkan.h) of an encode entry of the recorded RTX 5080: reported by
    // vaGetConfigAttributes, taken by vaCreateConfig as any set of the reported bits, and reported by
    // vaQueryConfigAttributes only for a configuration made with it. Decode entries do not report it.
    const auto queried = [&](VAConfigID id, uint32_t* value) {
        VAProfile profile = VAProfileNone;
        VAEntrypoint entrypoint = VAEntrypointVLD;
        std::vector<VAConfigAttrib> list(static_cast<size_t>(ctx.max_attributes));
        int count = 0;
        if (vtable.vaQueryConfigAttributes(&ctx, id, &profile, &entrypoint, list.data(), &count) != VA_STATUS_SUCCESS) {
            return false;
        }
        *value = VA_ATTRIB_NOT_SUPPORTED;
        for (int i = 0; i < count; i++) {
            if (ClientEnum(list[i].type) == VKVA_CONFIG_ATTRIB_ENCODE_SYNC) {
                *value = list[i].value;
            }
        }
        return true;
    };
    for (VAEntrypoint entrypoint : {VAEntrypointEncSlice, VAEntrypointEncSliceLP}) {
        const std::string name = (entrypoint == VAEntrypointEncSlice) ? "5: EncSlice: " : "5: EncSliceLP: ";
        VAConfigAttrib encodeSync = {};
        SetBits(&encodeSync.type, VKVA_CONFIG_ATTRIB_ENCODE_SYNC);
        Check(vtable.vaGetConfigAttributes(&ctx, VAProfileH264Main, entrypoint, &encodeSync, 1) == VA_STATUS_SUCCESS,
              name + "vaGetConfigAttributes of the encode-sync attribute");
        Check(encodeSync.value == VKVA_ENCODE_SYNC_ANY_THREAD, name + "the encode entry reports ANY_THREAD");
        uint32_t value = 0;
        config = VA_INVALID_ID;
        Check(vtable.vaCreateConfig(&ctx, VAProfileH264Main, entrypoint, nullptr, 0, &config) == VA_STATUS_SUCCESS,
              name + "a configuration without the attribute");
        Check(queried(config, &value) && (value == VA_ATTRIB_NOT_SUPPORTED), name + "is not reported when not set");
        vtable.vaDestroyConfig(&ctx, config);
        for (uint32_t bits : {VKVA_ENCODE_SYNC_ANY_THREAD, 0u}) {
            encodeSync.value = bits;
            config = VA_INVALID_ID;
            Check(vtable.vaCreateConfig(&ctx, VAProfileH264Main, entrypoint, &encodeSync, 1, &config) == VA_STATUS_SUCCESS,
                  name + "a configuration with the reported bits or none");
            Check(queried(config, &value) && (value == bits), name + "is reported as the client set it");
            vtable.vaDestroyConfig(&ctx, config);
        }
        encodeSync.value = VKVA_ENCODE_SYNC_ANY_THREAD | 0x2u;
        config = VA_INVALID_ID;
        Check(vtable.vaCreateConfig(&ctx, VAProfileH264Main, entrypoint, &encodeSync, 1, &config) == VA_STATUS_ERROR_INVALID_VALUE,
              name + "a bit the entry does not report is refused");
    }
    VAConfigAttrib decodeEncodeSync = {};
    SetBits(&decodeEncodeSync.type, VKVA_CONFIG_ATTRIB_ENCODE_SYNC);
    Check((vtable.vaGetConfigAttributes(&ctx, VAProfileH264Main, VAEntrypointVLD, &decodeEncodeSync, 1) == VA_STATUS_SUCCESS) &&
              (decodeEncodeSync.value == VA_ATTRIB_NOT_SUPPORTED),
          "5: a decode entry does not report the encode-sync attribute");
#else
    // 5. A driver built without the encode-sync attribute (VKVA_ENCODE_SYNC off) does not know its type: no
    // entry reports it, and an encode configuration that sets it is refused.
    for (VAEntrypoint entrypoint : {VAEntrypointEncSlice, VAEntrypointEncSliceLP, VAEntrypointVLD}) {
        const std::string name = (entrypoint == VAEntrypointEncSlice)     ? "5: EncSlice: "
                                 : (entrypoint == VAEntrypointEncSliceLP) ? "5: EncSliceLP: "
                                                                          : "5: VLD: ";
        VAConfigAttrib encodeSync = {};
        SetBits(&encodeSync.type, VKVA_CONFIG_ATTRIB_ENCODE_SYNC);
        Check((vtable.vaGetConfigAttributes(&ctx, VAProfileH264Main, entrypoint, &encodeSync, 1) == VA_STATUS_SUCCESS) &&
                  (encodeSync.value == VA_ATTRIB_NOT_SUPPORTED),
              name + "the encode-sync attribute is not reported");
        encodeSync.value = VKVA_ENCODE_SYNC_ANY_THREAD;
        config = VA_INVALID_ID;
        Check(vtable.vaCreateConfig(&ctx, VAProfileH264Main, entrypoint, &encodeSync, 1, &config) == VA_STATUS_ERROR_INVALID_VALUE,
              name + "a configuration that sets the encode-sync attribute is refused");
    }
#endif

    vtable.vaTerminate(&ctx);
    if (g_failures) {
        fprintf(stderr, "vkva-core-attrib-test: %d failures\n", g_failures);
        return 1;
    }
    printf("vkva-core-attrib-test: passed\n");
    return 0;
}

#endif  // VA_API_SUPPORT
