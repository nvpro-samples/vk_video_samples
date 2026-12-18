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
 * vkva-device-probe <DRM node> [probe file] [capabilities file]: the probe of the Vulkan device that
 * drives a DRM node, and the VA capabilities the driver makes of it (VkVaCapabilityModel.h), as the
 * text the device-free capability test (vkva_capability_test.cpp) reads. Opens the GPU: run it
 * under the machine's GPU lock. Without files, prints both.
 */

#if VA_API_SUPPORT

#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <fstream>
#include <string>

#include "VkVaCapabilityModel.h"
#include "VkVaDevice.h"

using namespace vk::video::vaapi;

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <DRM node> [probe file] [capabilities file]\n", argv[0]);
        return 2;
    }
    const int fd = open(argv[1], O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        fprintf(stderr, "cannot open %s\n", argv[1]);
        return 1;
    }
    VkVaDevice* device = nullptr;
    std::string error;
    if (VkVaDevice::Get(fd, &device, &error) != VA_STATUS_SUCCESS) {
        fprintf(stderr, "no device for %s: %s\n", argv[1], error.c_str());
        return 1;
    }
    const std::string probe = VkVaProbeToText(device->probe);
    const std::string caps = VkVaCapabilitiesToText(device->caps);
    if (argc >= 4) {
        std::ofstream(argv[2]) << probe;
        std::ofstream(argv[3]) << caps;
    } else {
        printf("%s%s", probe.c_str(), caps.c_str());
    }
    // The device stays: the process ends.
    return 0;
}

#endif  // VA_API_SUPPORT
