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
 * vkva-init-threads <render node | auto> [late | open | fork | upload]: vaInitialize and the configuration queries
 * start no thread, and no thread of the Vulkan driver is left when the process exits.
 * Chromium initializes VA in its GPU process before the sandbox starts, and the sandbox forks a broker
 * process that needs the process single-threaded then; the driver creates its VkDevice, which starts
 * the Vulkan driver's threads, at the first surface. Counts the process's threads (/proc/self/task)
 * before vaInitialize, after it, after every profile's entrypoints and attributes are queried, and
 * after a surface is created. The first three must be equal. vaTerminate keeps the VkDevice; the driver
 * destroys it when exit() runs its handlers, so the last count, from a handler that runs after the
 * driver's, must be the first one again. One of the queries is of the display's PCI id, which must be the one
 * sysfs has for the render node's device, unless VULKAN_VA_DEVICE_UUID names the GPU.
 *
 *   late  the process leaves main() with the display open, and an exit handler that it registered after the first
 *         surface closes it: no thread is left either.
 *   open  the process ends with the display open: its exit status must be 0.
 *   fork  a child process forked after the first surface opens a display of its own: the driver refuses it, because
 *         the VkDevice belongs to the parent.
 *   upload  the GPU still copies a derived image into the surface when the process destroys the surface and closes the
 *         display: no thread is left either.
 *
 * Exit 0 passes, 1 fails, 77 skips (no node where the driver initializes). Run with LIBVA_DRIVER_NAME=vulkan and
 * LIBVA_DRIVERS_PATH set.
 */

#if VA_API_SUPPORT

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>
#include <va/va.h>
#include <va/va_drm.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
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

// The PCI vendor id << 16 | device id of the node's device in sysfs; 0 for a device that is on no PCI bus.
uint32_t PciIdOf(int fd) {
    struct stat node = {};
    if (fstat(fd, &node) != 0) {
        return 0;
    }
    const std::string device =
        "/sys/dev/char/" + std::to_string(major(node.st_rdev)) + ":" + std::to_string(minor(node.st_rdev)) + "/device/";
    uint32_t id = 0;
    for (const char* name : {"vendor", "device"}) {
        unsigned int value = 0;
        FILE* file = fopen((device + name).c_str(), "r");
        const bool found = (file != nullptr) && (fscanf(file, "%x", &value) == 1);
        if (file != nullptr) {
            fclose(file);
        }
        if (!found) {
            return 0;
        }
        id = (id << 16) | value;
    }
    return id;
}

int g_before = 0;
int g_failures = 0;
VADisplay g_display = nullptr;

// The mode late: registered after the first surface, so exit() runs it before the handler that the driver registers
// with the VkDevice.
void CloseAtExit() { vaTerminate(g_display); }

// The mode fork: what the child does. Its exit status is 0 when the driver refuses it.
[[noreturn]] void OpenInChild(const std::string& node) {
    const int fd = open(node.c_str(), O_RDWR);
    const VADisplay display = (fd >= 0) ? vaGetDisplayDRM(fd) : nullptr;
    int major = 0, minor = 0;
    const VAStatus status = display ? vaInitialize(display, &major, &minor) : VA_STATUS_SUCCESS;
    printf("vaInitialize in a child of the process: %s\n", display ? vaErrorStr(status) : "no display");
    fflush(stdout);
    _exit((status != VA_STATUS_SUCCESS) ? 0 : 1);
}

// The mode upload: fills the surface through a derived image. vaUnmapBuffer starts the copy into the surface, and
// nothing waits for it.
bool Upload(VADisplay display, VASurfaceID surface) {
    VAImage image = {};
    if (vaDeriveImage(display, surface, &image) != VA_STATUS_SUCCESS) {
        return false;
    }
    void* bytes = nullptr;
    bool filled = vaMapBuffer(display, image.buf, &bytes) == VA_STATUS_SUCCESS;
    if (filled) {
        memset(bytes, 0x55, image.data_size);
        filled = vaUnmapBuffer(display, image.buf) == VA_STATUS_SUCCESS;
    }
    return (vaDestroyImage(display, image.image_id) == VA_STATUS_SUCCESS) && filled;
}

// Whether the child ends with status 0, within 30 seconds.
bool ChildPasses(pid_t child) {
    for (int i = 0; i < 300; i++) {
        int status = 0;
        const pid_t ended = waitpid(child, &status, WNOHANG);
        if (ended != 0) {
            return (ended == child) && WIFEXITED(status) && (WEXITSTATUS(status) == 0);
        }
        usleep(100000);
    }
    kill(child, SIGKILL);
    waitpid(child, nullptr, 0);
    return false;
}

// Registered before vaTerminate, so exit() runs it after the handler the driver registers there.
void CountAtExit() {
    int left = Threads();
    // The kernel can list a thread for a moment after it was joined.
    for (int i = 0; (i < 1000) && (left != g_before); i++) {
        usleep(1000);
        left = Threads();
    }
    if (left != g_before) {
        fprintf(stderr, "FAIL: %d threads when the process exits, %d before vaInitialize\n", left, g_before);
        g_failures++;
    }
    printf("%s\n", (g_failures == 0) ? "PASS" : "FAIL");
    fflush(stdout);
    if (g_failures != 0) {
        _exit(1);
    }
}

}  // namespace

int main(int argc, char** argv) {
    const std::string mode = (argc > 2) ? argv[2] : "";
    if (!mode.empty() && (mode != "late") && (mode != "open") && (mode != "fork") && (mode != "upload")) {
        fprintf(stderr, "unknown mode %s\n", mode.c_str());
        return 1;
    }
    std::vector<std::string> nodes;
    if ((argc > 1) && (strcmp(argv[1], "auto") != 0)) {
        nodes.push_back(argv[1]);
    } else {
        for (int minor = 128; minor < 138; minor++) {
            nodes.push_back("/dev/dri/renderD" + std::to_string(minor));
        }
    }
    g_before = Threads();
    int fd = -1;
    VADisplay display = nullptr;
    std::string opened;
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
            opened = node;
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
    VADisplayAttribute pciId = {};
    pciId.type = VADisplayPCIID;
    const VAStatus asked = vaGetDisplayAttributes(display, &pciId, 1);
    const bool answered = (asked == VA_STATUS_SUCCESS) && ((pciId.flags & VA_DISPLAY_ATTRIB_GETTABLE) != 0);
    // VULKAN_VA_DEVICE_UUID can name another GPU than the node's.
    const uint32_t expected = PciIdOf(fd);
    const bool same = (static_cast<uint32_t>(pciId.value) == expected) || (getenv("VULKAN_VA_DEVICE_UUID") != nullptr);
    if ((asked != VA_STATUS_SUCCESS) || ((expected != 0) && !(answered && same))) {
        fprintf(stderr, "FAIL: the display's PCI id is 0x%08x (%s), the one of %s 0x%08x\n", static_cast<uint32_t>(pciId.value),
                vaErrorStr(asked), opened.c_str(), expected);
        g_failures++;
    }
    const int queried = Threads();

    if (mode == "late") {
        atexit(CountAtExit);
    }
    VASurfaceID surface = VA_INVALID_SURFACE;
    // The mode upload takes a picture large enough for the GPU to be at its copy for a while.
    const unsigned int width = (mode == "upload") ? 4096 : 1920;
    const unsigned int height = (mode == "upload") ? 4096 : 1080;
    const VAStatus created = vaCreateSurfaces(display, VA_RT_FORMAT_YUV420, width, height, &surface, 1, nullptr, 0);
    const int withSurface = Threads();
    printf("threads: %d before vaInitialize, %d after it, %d after the queries of %d profiles, %d with a surface (%s)\n", g_before,
           initialized, queried, profileCount, withSurface, vaErrorStr(created));
    if (mode == "fork") {
        fflush(stdout);
        const pid_t child = fork();
        if (child == 0) {
            OpenInChild(opened);
        }
        if ((child < 0) || !ChildPasses(child)) {
            fprintf(stderr, "FAIL: a forked child got the VkDevice of its parent, or did not end\n");
            g_failures++;
        }
    }
    if ((mode == "upload") && (created == VA_STATUS_SUCCESS) && !Upload(display, surface)) {
        fprintf(stderr, "FAIL: no upload through a derived image\n");
        g_failures++;
    }
    if (created == VA_STATUS_SUCCESS) {
        vaDestroySurfaces(display, &surface, 1);
    }
    if (mode == "late") {
        g_display = display;
        atexit(CloseAtExit);
    } else if (mode != "open") {
        atexit(CountAtExit);
        vaTerminate(display);
        close(fd);
    }

    if (initialized != g_before) {
        fprintf(stderr, "FAIL: vaInitialize started %d threads\n", initialized - g_before);
        g_failures++;
    }
    if (queried != initialized) {
        fprintf(stderr, "FAIL: the configuration queries started %d threads\n", queried - initialized);
        g_failures++;
    }
    if (created != VA_STATUS_SUCCESS) {
        fprintf(stderr, "FAIL: vaCreateSurfaces: %s\n", vaErrorStr(created));
        g_failures++;
    }
    if (mode == "open") {
        printf("%s\n", (g_failures == 0) ? "PASS when the exit status is 0" : "FAIL");
        return (g_failures == 0) ? 0 : 1;
    }
    return 0;  // CountAtExit has the verdict
}

#endif  // VA_API_SUPPORT
