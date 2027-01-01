/*
 * Copyright 2027 NVIDIA Corporation.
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
 * vkva-egl-formats-test <stand-in libEGL.so.1> <stand-in libplacebo.so>: the name of an exported chroma plane
 * (VkVaEglFormats.h) without EGL, with an EGL library that has no current display, with displays that list either name,
 * both or none, and with libplacebo in the process. Each for a device whose own EGL lists GR88 and GR1616, and for one
 * whose EGL lists RG88 and RG1616. Device-free.
 */

#if VA_API_SUPPORT

#include "VkVaEglFormats.h"

#include <dlfcn.h>
#include <link.h>

#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "vkva_fake_egl.h"

namespace {

using vk::video::vaapi::VkVaCurrentEglFormats;
using vk::video::vaapi::VkVaExportedPlaneName;

constexpr uint32_t Fourcc(char a, char b, char c, char d) {
    return static_cast<uint32_t>(a) | (static_cast<uint32_t>(b) << 8) | (static_cast<uint32_t>(c) << 16) |
           (static_cast<uint32_t>(d) << 24);
}
constexpr uint32_t kR8 = Fourcc('R', '8', ' ', ' ');
constexpr uint32_t kGr88 = Fourcc('G', 'R', '8', '8'), kRg88 = Fourcc('R', 'G', '8', '8');
constexpr uint32_t kGr1616 = Fourcc('G', 'R', '3', '2'), kRg1616 = Fourcc('R', 'G', '3', '2');

// The names of the two chroma texels, of 8-bit and of 16-bit samples.
struct Names {
    uint32_t name8;
    uint32_t name16;
};
constexpr Names kDrm = {kGr88, kGr1616};
constexpr Names kEgl = {kRg88, kRg1616};
constexpr char kImport[] = "EGL_KHR_image_base EGL_EXT_image_dma_buf_import EGL_EXT_image_dma_buf_import_modifiers";

int g_failures = 0;

// The names for a device whose own EGL lists GR88 and GR1616, and for one whose EGL lists RG88 and RG1616.
void Expect(const char* what, Names gr, Names rg) {
    for (const bool eglNamesRg : {false, true}) {
        const Names& expected = eglNamesRg ? rg : gr;
        const Names got = {VkVaExportedPlaneName(kGr88, kRg88, eglNamesRg), VkVaExportedPlaneName(kGr1616, kRg1616, eglNamesRg)};
        if ((got.name8 != expected.name8) || (got.name16 != expected.name16)) {
            fprintf(stderr, "FAIL: %s, %s device: the chroma planes are %.4s and %.4s, not %.4s and %.4s\n", what,
                    eglNamesRg ? "an RG88" : "a GR88", reinterpret_cast<const char*>(&got.name8),
                    reinterpret_cast<const char*>(&got.name16), reinterpret_cast<const char*>(&expected.name8),
                    reinterpret_cast<const char*>(&expected.name16));
            g_failures++;
        }
    }
}

void Check(const char* what, bool right) {
    if (!right) {
        fprintf(stderr, "FAIL: %s\n", what);
        g_failures++;
    }
}

// Whether the process has a library whose file name begins with name.
bool Loaded(const char* name) {
    return dl_iterate_phdr(
               [](dl_phdr_info* info, size_t, void* data) {
                   const char* const file = strrchr(info->dlpi_name, '/');
                   const char* const wanted = static_cast<const char*>(data);
                   return ((file != nullptr) && (strncmp(file + 1, wanted, strlen(wanted)) == 0)) ? 1 : 0;
               },
               const_cast<char*>(name)) != 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: %s <stand-in libEGL.so.1> <stand-in libplacebo.so>\n", argv[0]);
        return 2;
    }
    Expect("no EGL in the process", kDrm, kEgl);
    Check("the query loads no library", !Loaded("libEGL.so") && !Loaded("libplacebo.so"));

    // As a plugin's library: its symbols are not global.
    void* library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (library == nullptr) {
        fprintf(stderr, "FAIL: %s\n", dlerror());
        return 1;
    }
    const auto set = reinterpret_cast<FakeEglSetFunction>(dlsym(library, "fakeEglSet"));
    const auto makeCurrent = reinterpret_cast<FakeEglMakeCurrentFunction>(dlsym(library, "fakeEglMakeCurrent"));
    const auto queryCalls = reinterpret_cast<FakeEglQueryCallsFunction>(dlsym(library, "fakeEglQueryCalls"));
    if ((set == nullptr) || (makeCurrent == nullptr) || (queryCalls == nullptr)) {
        fprintf(stderr, "FAIL: %s is not the stand-in EGL\n", argv[1]);
        return 1;
    }
    int display = 0;
    const FakeEgl rgOnly = {kImport, true, {kR8, kRg88, kRg1616}, 3, 3, 0};

    set(&rgOnly);
    Expect("no current display", kDrm, kEgl);
    makeCurrent(&display);
    Expect("a display that lists RG88 and RG1616", kEgl, kEgl);
    Check("the formats of the display", VkVaCurrentEglFormats() == std::vector<uint32_t>({kR8, kRg88, kRg1616}));
    std::thread([] { Expect("another thread, without a current display", kDrm, kEgl); }).join();

    FakeEgl egl = rgOnly;
    egl.formats[1] = kGr88;
    egl.formats[2] = kGr1616;
    set(&egl);
    Expect("a display that lists GR88 and GR1616", kDrm, kDrm);

    egl = {kImport, true, {kRg88, kGr88, kRg1616, kGr1616}, 4, 4, 0};
    set(&egl);
    Expect("a display that lists both names", kDrm, kDrm);

    egl = {kImport, true, {kR8, kRg88}, 2, 2, 0};
    set(&egl);
    Expect("a display that lists RG88 and neither 16-bit name", {kRg88, kGr1616}, {kRg88, kGr1616});

    egl = rgOnly;
    egl.extensions = "EGL_KHR_image_base EGL_EXT_image_dma_buf_import";
    set(&egl);
    Expect("a display without the modifier extension", kDrm, kEgl);
    Check("no query of a display without the extension", queryCalls() == 0);
    egl.extensions = nullptr;
    set(&egl);
    Expect("a display without an extension string", kDrm, kEgl);

    egl = rgOnly;
    egl.hasFunction = false;
    set(&egl);
    Expect("an EGL without the query", kDrm, kEgl);

    for (int call : {1, 2}) {
        egl = rgOnly;
        egl.failingCall = call;
        set(&egl);
        Check(("query " + std::to_string(call) + " fails").c_str(), VkVaCurrentEglFormats().empty());
    }

    // The list can change between the two queries.
    egl = rgOnly;
    egl.reportedCount = 2;
    set(&egl);
    Check("more formats than reported", VkVaCurrentEglFormats() == std::vector<uint32_t>({kR8, kRg88}));
    egl.reportedCount = 8;
    set(&egl);
    Check("fewer formats than reported", VkVaCurrentEglFormats() == std::vector<uint32_t>({kR8, kRg88, kRg1616}));
    for (int count : {0, -1}) {
        egl = rgOnly;
        egl.reportedCount = count;
        set(&egl);
        Expect("a display that reports no format", kDrm, kEgl);
    }

    // libplacebo decides only without a display that lists its formats.
    void* placebo = dlopen(argv[2], RTLD_NOW | RTLD_LOCAL);
    if (placebo == nullptr) {
        fprintf(stderr, "FAIL: %s\n", dlerror());
        return 1;
    }
    set(&rgOnly);
    Expect("libplacebo and a display that lists RG88 and RG1616", kEgl, kEgl);
    makeCurrent(nullptr);
    Expect("libplacebo and no current display", kDrm, kDrm);
    dlclose(library);
    Check("the query keeps no reference to the EGL library", !Loaded("libEGL.so"));
    Expect("libplacebo and no EGL in the process", kDrm, kDrm);
    dlclose(placebo);
    Check("the query keeps no reference to libplacebo", !Loaded("libplacebo.so"));
    Expect("after both libraries are unloaded", kDrm, kEgl);

    if (g_failures != 0) {
        printf("%d failures\n", g_failures);
        return 1;
    }
    printf("passed, 0 failures\n");
    return 0;
}

#else

int main() { return 77; }

#endif  // VA_API_SUPPORT
