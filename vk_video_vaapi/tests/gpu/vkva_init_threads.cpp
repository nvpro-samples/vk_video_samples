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
 * vkva-init-threads <render node | auto>: vaInitialize and the configuration queries start no thread.
 * Chromium initializes VA in its GPU process before the sandbox starts, and the sandbox forks a broker
 * process that needs the process single-threaded then; the driver creates its VkDevice, which starts
 * the Vulkan driver's threads, at the first surface. Counts the process's threads (/proc/self/task)
 * before vaInitialize, after it, after every profile's entrypoints and attributes are queried, and
 * after a surface is created. The first three must be equal. Exit 0 passes, 1 fails, 77 skips (no node
 * where the driver initializes). Run with LIBVA_DRIVER_NAME=vulkan and LIBVA_DRIVERS_PATH set.
 */

#if VA_API_SUPPORT

#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int Threads() {
    DIR* tasks = opendir("/proc/self/task");
    if (tasks == nullptr) {
        return -1;
    }
    int count = 0;
    for (dirent* entry = readdir(tasks); entry != nullptr; entry = readdir(tasks)) {
        count += (entry->d_name[0] != '.') ? 1 : 0;
    }
    closedir(tasks);
    return count;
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
    const int before = Threads();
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
    const int initialized = Threads();

    std::vector<VAProfile> profiles(static_cast<size_t>(vaMaxNumProfiles(display)));
    int profileCount = 0;
    vaQueryConfigProfiles(display, profiles.data(), &profileCount);
    profiles.resize(static_cast<size_t>(profileCount));
    for (VAProfile profile : profiles) {
        std::vector<VAEntrypoint> entrypoints(static_cast<size_t>(vaMaxNumEntrypoints(display)));
        int entrypointCount = 0;
        if (vaQueryConfigEntrypoints(display, profile, entrypoints.data(), &entrypointCount) != VA_STATUS_SUCCESS) {
            continue;
        }
        for (int i = 0; i < entrypointCount; i++) {
            VAConfigAttrib attribute = {VAConfigAttribRTFormat, 0};
            vaGetConfigAttributes(display, profile, entrypoints[static_cast<size_t>(i)], &attribute, 1);
        }
    }
    const int queried = Threads();

    VASurfaceID surface = VA_INVALID_SURFACE;
    const VAStatus created = vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, 1920, 1080, &surface, 1, nullptr, 0);
    const int withSurface = Threads();
    printf("threads: %d before vaInitialize, %d after it, %d after the queries of %d profiles, %d with a surface (%s)\n", before,
           initialized, queried, profileCount, withSurface, vaErrorStr(created));
    if (created == VA_STATUS_SUCCESS) {
        vaDestroySurfaces(display, &surface, 1);
    }
    vaTerminate(display);
    close(fd);

    int failures = 0;
    if (initialized != before) {
        fprintf(stderr, "FAIL: vaInitialize started %d threads\n", initialized - before);
        failures++;
    }
    if (queried != initialized) {
        fprintf(stderr, "FAIL: the configuration queries started %d threads\n", queried - initialized);
        failures++;
    }
    if (created != VA_STATUS_SUCCESS) {
        fprintf(stderr, "FAIL: vaCreateSurfaces: %s\n", vaErrorStr(created));
        failures++;
    }
    printf("%s\n", (failures == 0) ? "PASS" : "FAIL");
    return (failures == 0) ? 0 : 1;
}

#endif  // VA_API_SUPPORT
