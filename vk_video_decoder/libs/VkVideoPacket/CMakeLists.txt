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

# vkvideo-packet: the packet trace, the packet record and its replay (README.md). It makes no Vulkan
# call, so the device-free tools link it as the decoder does. Linked statically, with hidden symbols.
add_library(vkvideo-packet STATIC
    src/PacketBlob.cpp
    src/PacketParameterSets.cpp
    src/PacketRecord.cpp
    src/PacketRecordFormat.h
    src/PacketReplay.cpp
    src/PacketTrace.cpp
    include/vkvideo_packet/PacketBlob.h
    include/vkvideo_packet/PacketParameterSets.h
    include/vkvideo_packet/PacketRecord.h
    include/vkvideo_packet/PacketStdCanonical.h
    include/vkvideo_packet/PacketTrace.h
)
target_include_directories(vkvideo-packet PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${VK_VIDEO_DECODER_LIBS_INCLUDE_ROOT}
    ${VK_VIDEO_COMMON_LIBS_SOURCE_ROOT}
    ${VULKAN_VIDEO_APIS_INCLUDE}
    ${VULKAN_HEADERS_INCLUDE_DIR}
)
target_compile_definitions(vkvideo-packet PRIVATE VK_NO_PROTOTYPES)
target_link_libraries(vkvideo-packet PUBLIC vkvideo-dpb)
set_target_properties(vkvideo-packet PROPERTIES
    CXX_VISIBILITY_PRESET hidden
    POSITION_INDEPENDENT_CODE ON
)
