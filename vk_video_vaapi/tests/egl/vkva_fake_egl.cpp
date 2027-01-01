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
 * A stand-in for libEGL.so.1 with the functions that VkVaEglFormats.cpp calls, for vkva-egl-formats-test. Its display,
 * its extensions and the formats it lists are what the test sets.
 */

#include "vkva_fake_egl.h"

#include <cstring>

namespace {

FakeEgl g_egl;
thread_local void* t_display = nullptr;
int g_calls = 0;

unsigned int QueryFormats(void* display, int32_t maxFormats, int32_t* formats, int32_t* count) {
    g_calls++;
    if ((display != t_display) || (g_egl.failingCall == g_calls)) {
        return 0;
    }
    if (maxFormats <= 0) {
        *count = g_egl.reportedCount;
        return 1;
    }
    int32_t written = 0;
    while ((written < maxFormats) && (written < g_egl.formatCount)) {
        formats[written] = static_cast<int32_t>(g_egl.formats[written]);
        written++;
    }
    *count = g_egl.formatCount;
    return 1;
}

}  // namespace

extern "C" {

void fakeEglSet(const FakeEgl* egl) {
    g_egl = *egl;
    g_calls = 0;
}

void fakeEglMakeCurrent(void* display) { t_display = display; }

int fakeEglQueryCalls() { return g_calls; }

void* eglGetCurrentDisplay() { return t_display; }

const char* eglQueryString(void* display, int32_t name) {
    constexpr int32_t kExtensions = 0x3055;
    return ((display == t_display) && (name == kExtensions)) ? g_egl.extensions : nullptr;
}

void (*eglGetProcAddress(const char* name))() {
    return (g_egl.hasFunction && (strcmp(name, "eglQueryDmaBufFormatsEXT") == 0)) ? reinterpret_cast<void (*)()>(QueryFormats)
                                                                                  : nullptr;
}

}  // extern "C"
