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

#if VA_API_SUPPORT

#include "VkVaEglFormats.h"

#include <dlfcn.h>
#include <link.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>

namespace vk {
namespace video {
namespace vaapi {
namespace {

// The part of EGL the query uses. The driver neither links EGL nor needs its headers.
using EglDisplay = void*;
using EglInt = int32_t;
using EglBoolean = unsigned int;
constexpr EglInt kEglExtensions = 0x3055;

// The path of a loaded library whose file name begins with name, as the loader knows it. Empty when none is loaded.
std::string LoadedLibrary(const char* name) {
    struct Search {
        const char* name;
        std::string path;
    } search = {name, {}};
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* data) {
            auto* const wanted = static_cast<Search*>(data);
            const char* file = strrchr(info->dlpi_name, '/');
            file = (file == nullptr) ? info->dlpi_name : file + 1;
            if (strncmp(file, wanted->name, strlen(wanted->name)) != 0) {
                return 0;
            }
            wanted->path = info->dlpi_name;
            return 1;
        },
        &search);
    return search.path;
}

template <typename T>
T Symbol(void* library, const char* name) {
    return reinterpret_cast<T>(dlsym(library, name));
}

}  // namespace

std::vector<uint32_t> VkVaCurrentEglFormats() {
    // dlopen alone searches the disk for a library that is not loaded, which a sandbox may refuse.
    const std::string path = LoadedLibrary("libEGL.so.1");
    if (path.empty()) {
        return {};
    }
    // A reference that keeps the library loaded during the calls.
    const std::unique_ptr<void, int (*)(void*)> egl(dlopen(path.c_str(), RTLD_LAZY | RTLD_NOLOAD), dlclose);
    if (!egl) {
        return {};
    }
    const auto getCurrentDisplay = Symbol<EglDisplay (*)()>(egl.get(), "eglGetCurrentDisplay");
    const auto queryString = Symbol<const char* (*)(EglDisplay, EglInt)>(egl.get(), "eglQueryString");
    const auto getProcAddress = Symbol<void (*(*)(const char*))()>(egl.get(), "eglGetProcAddress");
    if ((getCurrentDisplay == nullptr) || (queryString == nullptr) || (getProcAddress == nullptr)) {
        return {};
    }
    const EglDisplay display = getCurrentDisplay();
    if (display == nullptr) {
        return {};
    }
    // eglGetProcAddress may return a function that the display does not support.
    const char* extensions = queryString(display, kEglExtensions);
    if ((extensions == nullptr) || (strstr(extensions, "EGL_EXT_image_dma_buf_import_modifiers") == nullptr)) {
        return {};
    }
    const auto queryFormats =
        reinterpret_cast<EglBoolean (*)(EglDisplay, EglInt, EglInt*, EglInt*)>(getProcAddress("eglQueryDmaBufFormatsEXT"));
    EglInt count = 0;
    if ((queryFormats == nullptr) || !queryFormats(display, 0, nullptr, &count) || (count <= 0)) {
        return {};
    }
    std::vector<EglInt> formats(static_cast<size_t>(count));
    if (!queryFormats(display, count, formats.data(), &count) || (count <= 0)) {
        return {};
    }
    return {formats.begin(), formats.begin() + std::min<ptrdiff_t>(count, static_cast<ptrdiff_t>(formats.size()))};
}

uint32_t VkVaExportedPlaneName(uint32_t drmName, uint32_t eglName, bool eglNamesRg) {
    const std::vector<uint32_t> formats = VkVaCurrentEglFormats();
    if (formats.empty()) {
        return (eglNamesRg && LoadedLibrary("libplacebo.so").empty()) ? eglName : drmName;
    }
    const auto lists = [&formats](uint32_t name) { return std::find(formats.begin(), formats.end(), name) != formats.end(); };
    return (lists(eglName) && !lists(drmName)) ? eglName : drmName;
}

}  // namespace vaapi
}  // namespace video
}  // namespace vk

#endif  // VA_API_SUPPORT
