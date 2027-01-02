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
 * vkva-shared-sync <render node | auto>: the shared-surface sync attribute (va_vulkan.h) through libva, as a
 * client sees it. Each shared decode profile must report END_PICTURE and CLIENT, may report
 * DMABUF_FENCE, must take each reported mode in vaCreateConfig and name it in vaQueryConfigAttributes, must
 * not report the attribute for a configuration made without it, and must refuse two modes at once. Prints each profile's modes.
 * Private profiles must reject explicit modes. Exit 0 passes, 1 fails, 77 skips (no driver or no shared
 * decode profiles). Run with LIBVA_DRIVER_NAME=vulkan and LIBVA_DRIVERS_PATH set.
 */

#if VA_API_SUPPORT

#include <fcntl.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_str.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "va_vulkan.h"

namespace {

int g_failures = 0;

void Check(bool condition, const std::string& what) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", what.c_str());
        g_failures++;
    }
}

VAConfigAttrib SyncAttribute(uint32_t value) {
    VAConfigAttrib attribute = {};
    const uint32_t type = VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC;
    memcpy(&attribute.type, &type, sizeof(type));
    attribute.value = value;
    return attribute;
}

}  // namespace

int main(int argc, char** argv) {
    std::vector<std::string> nodes;
    if ((argc > 1) && (strcmp(argv[1], "auto") != 0)) {
        nodes.push_back(argv[1]);
    } else {
        for (int minor = 128; minor < 138; minor++) {
            nodes.push_back("/dev/dri/renderD" + std::to_string(minor));
        }
    }
    int fd = -1;
    VADisplay display = nullptr;
    for (const std::string& node : nodes) {
        fd = open(node.c_str(), O_RDWR);
        if (fd < 0) {
            continue;
        }
        display = vaGetDisplayDRM(fd);
        int major = 0, minor = 0;
        if (display && (vaInitialize(display, &major, &minor) == VA_STATUS_SUCCESS) &&
            (strstr(vaQueryVendorString(display), "Vulkan Video VA-API driver") != nullptr)) {
            printf("%s: %s\n", node.c_str(), vaQueryVendorString(display));
            break;
        }
        if (display) {
            vaTerminate(display);
        }
        display = nullptr;
        close(fd);
        fd = -1;
    }
    if (!display) {
        printf("SKIP: no render node where vulkan_drv_video.so initializes\n");
        return 77;
    }

    std::vector<VAProfile> profiles(static_cast<size_t>(vaMaxNumProfiles(display)));
    int profileCount = 0;
    Check(vaQueryConfigProfiles(display, profiles.data(), &profileCount) == VA_STATUS_SUCCESS, "vaQueryConfigProfiles");
    profiles.resize(static_cast<size_t>(profileCount));
    int decodeProfiles = 0, sharedProfiles = 0;
    for (VAProfile profile : profiles) {
        std::vector<VAEntrypoint> entrypoints(static_cast<size_t>(vaMaxNumEntrypoints(display)));
        int entrypointCount = 0;
        if (vaQueryConfigEntrypoints(display, profile, entrypoints.data(), &entrypointCount) != VA_STATUS_SUCCESS) {
            Check(false, std::string(vaProfileStr(profile)) + ": vaQueryConfigEntrypoints");
            continue;
        }
        entrypoints.resize(static_cast<size_t>(entrypointCount));
        bool decodes = false;
        for (VAEntrypoint entrypoint : entrypoints) {
            decodes = decodes || (entrypoint == VAEntrypointVLD);
        }
        if (!decodes) {
            continue;
        }
        decodeProfiles++;
        const std::string name = vaProfileStr(profile);
        VAConfigAttrib query = SyncAttribute(0);
        Check(vaGetConfigAttributes(display, profile, VAEntrypointVLD, &query, 1) == VA_STATUS_SUCCESS,
              name + ": vaGetConfigAttributes");
        const uint32_t modes = (query.value == VA_ATTRIB_NOT_SUPPORTED) ? 0 : query.value;
        if (query.value == VA_ATTRIB_NOT_SUPPORTED) {
            printf("%-28s no shared decode completion\n", name.c_str());
        } else {
            sharedProfiles++;
            printf("%-28s modes 0x%x%s%s%s\n", name.c_str(), modes,
                   (modes & VKVA_SHARED_SURFACE_SYNC_END_PICTURE) ? " end-picture" : "",
                   (modes & VKVA_SHARED_SURFACE_SYNC_CLIENT) ? " client" : "",
                   (modes & VKVA_SHARED_SURFACE_SYNC_DMABUF_FENCE) ? " dmabuf-fence" : "");
            Check((modes & VKVA_SHARED_SURFACE_SYNC_END_PICTURE) && (modes & VKVA_SHARED_SURFACE_SYNC_CLIENT),
                  name + ": END_PICTURE and CLIENT are reported");
        }
        const auto reject = [&](uint32_t mode) {
            VAConfigAttrib attribute = SyncAttribute(mode);
            VAConfigID refused = VA_INVALID_ID;
            Check(vaCreateConfig(display, profile, VAEntrypointVLD, &attribute, 1, &refused) == VA_STATUS_ERROR_INVALID_VALUE,
                  name + ": vaCreateConfig refuses mode " + std::to_string(mode));
            if (refused != VA_INVALID_ID) {
                vaDestroyConfig(display, refused);
            }
        };
        reject(VKVA_SHARED_SURFACE_SYNC_END_PICTURE | VKVA_SHARED_SURFACE_SYNC_CLIENT);
        for (uint32_t mode = 1; mode <= VKVA_SHARED_SURFACE_SYNC_DMABUF_FENCE; mode <<= 1) {
            if (!(modes & mode)) {
                reject(mode);
                continue;
            }
            VAConfigAttrib chosen = SyncAttribute(mode);
            VAConfigID config = VA_INVALID_ID;
            Check(vaCreateConfig(display, profile, VAEntrypointVLD, &chosen, 1, &config) == VA_STATUS_SUCCESS,
                  name + ": vaCreateConfig takes mode " + std::to_string(mode));
            if (config == VA_INVALID_ID) {
                continue;
            }
            std::vector<VAConfigAttrib> attributes(static_cast<size_t>(vaMaxNumConfigAttributes(display)));
            int attributeCount = 0;
            VAProfile queriedProfile = VAProfileNone;
            VAEntrypoint queriedEntrypoint = VAEntrypointVLD;
            Check(vaQueryConfigAttributes(display, config, &queriedProfile, &queriedEntrypoint, attributes.data(),
                                          &attributeCount) == VA_STATUS_SUCCESS,
                  name + ": vaQueryConfigAttributes");
            bool named = false;
            for (int i = 0; i < attributeCount; i++) {
                uint32_t type = 0;
                memcpy(&type, &attributes[static_cast<size_t>(i)].type, sizeof(type));
                named = named ||
                        ((type == VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC) && (attributes[static_cast<size_t>(i)].value == mode));
            }
            Check(named, name + ": the configuration names mode " + std::to_string(mode));
            vaDestroyConfig(display, config);
        }
        // A configuration made without the attribute keeps END_PICTURE and does not report it.
        VAConfigID plain = VA_INVALID_ID;
        Check(vaCreateConfig(display, profile, VAEntrypointVLD, nullptr, 0, &plain) == VA_STATUS_SUCCESS,
              name + ": vaCreateConfig without the attribute");
        if (plain != VA_INVALID_ID) {
            std::vector<VAConfigAttrib> attributes(static_cast<size_t>(vaMaxNumConfigAttributes(display)));
            int attributeCount = 0;
            VAProfile queriedProfile = VAProfileNone;
            VAEntrypoint queriedEntrypoint = VAEntrypointVLD;
            Check(vaQueryConfigAttributes(display, plain, &queriedProfile, &queriedEntrypoint, attributes.data(),
                                          &attributeCount) == VA_STATUS_SUCCESS,
                  name + ": vaQueryConfigAttributes without the attribute");
            for (int i = 0; i < attributeCount; i++) {
                uint32_t type = 0;
                memcpy(&type, &attributes[static_cast<size_t>(i)].type, sizeof(type));
                Check(type != VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC,
                      name + ": a configuration without the attribute does not report it");
            }
            vaDestroyConfig(display, plain);
        }
    }
    Check(decodeProfiles > 0, "the driver offers decode profiles");
    vaTerminate(display);
    close(fd);
    if (g_failures) {
        fprintf(stderr, "vkva-shared-sync: %d failures\n", g_failures);
        return 1;
    }
    if (sharedProfiles == 0) {
        printf("SKIP: %d private decode profiles, all rejected explicit sync modes\n", decodeProfiles);
        return 77;
    }
    printf("vkva-shared-sync: passed, %d decode profiles (%d shared)\n", decodeProfiles, sharedProfiles);
    return 0;
}

#endif  // VA_API_SUPPORT
