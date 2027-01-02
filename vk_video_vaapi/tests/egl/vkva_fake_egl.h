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

#ifndef VKVA_FAKE_EGL_H_
#define VKVA_FAKE_EGL_H_

#include <cstdint>

// What the stand-in EGL library reports for its display.
struct FakeEgl {
    const char* extensions;  // eglQueryString(EGL_EXTENSIONS), or null
    bool hasFunction;        // eglGetProcAddress knows eglQueryDmaBufFormatsEXT
    uint32_t formats[8];     // the formats, of which formatCount are valid
    int32_t formatCount;
    int32_t reportedCount;  // the count that the query without an array returns
    int32_t failingCall;    // the number of the query that fails, 0 for none
};

// The controls of the library: what it reports, the calling thread's current display, and the queries since the last set.
using FakeEglSetFunction = void (*)(const FakeEgl*);
using FakeEglMakeCurrentFunction = void (*)(void*);
using FakeEglQueryCallsFunction = int (*)();

#endif  // VKVA_FAKE_EGL_H_
