# Copyright 2026 NVIDIA Corporation.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#    http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# How the decoder produces its linear output (VkVideoDecoderChooseLinearOutputPath): the function
# is defined in its header and needs no library and no device.
add_executable(vk-video-decoder-linear-output-path src/main.cpp)
target_include_directories(vk-video-decoder-linear-output-path PRIVATE
    ${CMAKE_SOURCE_DIR}/vk_video_decoder/libs
    ${VULKAN_HEADERS_INCLUDE_DIR}
)

add_test(NAME DecoderLinearOutputPath COMMAND $<TARGET_FILE:vk-video-decoder-linear-output-path>)
# LABELS: this is the CI gating set. See the top-level CMakeLists.txt note.
set_tests_properties(DecoderLinearOutputPath PROPERTIES LABELS "device-free")
