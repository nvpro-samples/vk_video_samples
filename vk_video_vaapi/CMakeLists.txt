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

# The VA-API driver on Vulkan Video. It builds against the libva headers and never links libva:
# libva loads the driver. VAAPI_INCLUDE_DIR names the directory that holds va/va.h; empty, it comes
# from pkg-config's libva, or the compiler's default include path.
set(VAAPI_INCLUDE_DIR "" CACHE PATH "Directory holding va/va.h; empty: pkg-config libva")
if(NOT VAAPI_INCLUDE_DIR)
    find_package(PkgConfig QUIET)
    if(PKG_CONFIG_FOUND)
        pkg_check_modules(VKVA_LIBVA QUIET libva)
    endif()
    find_path(VKVA_VA_INCLUDE_DIR va/va.h HINTS ${VKVA_LIBVA_INCLUDE_DIRS})
else()
    find_path(VKVA_VA_INCLUDE_DIR va/va.h PATHS ${VAAPI_INCLUDE_DIR} NO_DEFAULT_PATH)
endif()
if(NOT VKVA_VA_INCLUDE_DIR)
    message(WARNING "VA-API driver: va/va.h not found; set VAAPI_INCLUDE_DIR or install the libva headers. Not building it.")
    return()
endif()
# VA-API 1.17 (libva 2.17) is the oldest the driver builds with: it names the AV1 encode fields and the encode
# attributes the driver reports.
file(STRINGS "${VKVA_VA_INCLUDE_DIR}/va/va_version.h" VKVA_VA_VERSION_LINES REGEX "^#define VA_M(AJOR|INOR)_VERSION +[0-9]+")
string(REGEX REPLACE ".*VA_MAJOR_VERSION +([0-9]+).*" "\\1" VKVA_VA_MAJOR "${VKVA_VA_VERSION_LINES}")
string(REGEX REPLACE ".*VA_MINOR_VERSION +([0-9]+).*" "\\1" VKVA_VA_MINOR "${VKVA_VA_VERSION_LINES}")
if(NOT VKVA_VA_MAJOR MATCHES "^[0-9]+$" OR NOT VKVA_VA_MINOR MATCHES "^[0-9]+$" OR
   "${VKVA_VA_MAJOR}.${VKVA_VA_MINOR}" VERSION_LESS 1.17)
    message(WARNING "VA-API driver: the libva headers in ${VKVA_VA_INCLUDE_DIR} are VA-API ${VKVA_VA_MAJOR}.${VKVA_VA_MINOR}; "
                    "it needs 1.17 (libva 2.17) or newer. Not building it.")
    return()
endif()
message(STATUS "VA-API driver: libva headers in ${VKVA_VA_INCLUDE_DIR}, VA-API ${VKVA_VA_MAJOR}.${VKVA_VA_MINOR}")

set(VKVA_WARNINGS -Wall -Wextra)

# The capture format: written by the driver, read by the tests and tools.
add_library(vkvideo-vaapi-trace STATIC
    src/trace/VkVaTrace.cpp
    src/trace/VkVaTrace.h
)
target_include_directories(vkvideo-vaapi-trace PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/trace)
set_target_properties(vkvideo-vaapi-trace PROPERTIES POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden)
target_compile_options(vkvideo-vaapi-trace PRIVATE ${VKVA_WARNINGS})

# The driver core: VA entry points, object tables and picture records over a backend.
add_library(vkvideo-vaapi-core STATIC
    src/core/VkVaBackend.h
    src/core/VkVaDriver.cpp
    src/core/VkVaDriver.h
    src/core/VkVaObjects.h
    src/core/VkVaVideoProc.cpp
    src/core/VkVaVideoProc.h
)
target_include_directories(vkvideo-vaapi-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/core ${CMAKE_CURRENT_SOURCE_DIR}/include ${VKVA_VA_INCLUDE_DIR})
target_link_libraries(vkvideo-vaapi-core PUBLIC vkvideo-vaapi-trace)
set_target_properties(vkvideo-vaapi-core PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_compile_options(vkvideo-vaapi-core PRIVATE ${VKVA_WARNINGS})

# The VA translators, device-free: VA pictures as decode packets (VkVaDecode.h), with the reference
# entries of the slot mapper (vvs_dpb_map.h).
add_library(vkvideo-vaapi-decode STATIC
    src/decode/VkVaDecode.cpp
    src/decode/VkVaDecode.h
    src/decode/VkVaDecodeAV1.cpp
    src/decode/VkVaDecodeCodecs.h
    src/decode/VkVaDecodeH264.cpp
    src/decode/VkVaDecodeH265.cpp
    src/decode/VkVaDecodeVP9.cpp
    src/decode/VkVaHeaderBits.h
    src/decode/VkVaReferences.h
    src/decode/VkVaReferencesH264.cpp
    src/decode/VkVaReferencesH265.cpp
    src/decode/VkVaReferencesAV1.cpp
    src/decode/VkVaReferencesVP9.cpp
)
target_include_directories(vkvideo-vaapi-decode PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/decode ${VKVA_VA_INCLUDE_DIR} ${VULKAN_HEADERS_INCLUDE_DIR})
# vkvideo-packet brings the decode packet's headers (vkvideo_parser/VkVideoDecodePacket.h).
target_link_libraries(vkvideo-vaapi-decode PUBLIC vkvideo-dpb vkvideo-packet)
set_target_properties(vkvideo-vaapi-decode PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_compile_options(vkvideo-vaapi-decode PRIVATE ${VKVA_WARNINGS})

# The encode translators, device-free: VA encode configurations from Vulkan encode probes, and the
# H.264, H.265 and AV1 translators from a VA picture's buffers to an encode packet.
add_library(vkvideo-vaapi-encode STATIC
    src/encode/VkVaAV1Encode.cpp
    src/encode/VkVaAV1Encode.h
    src/encode/VkVaAV1Syntax.cpp
    src/encode/VkVaAV1Syntax.h
    src/encode/VkVaEncodeBits.h
    src/encode/VkVaEncodeCaps.cpp
    src/encode/VkVaEncodeCaps.h
    src/encode/VkVaEncodeInput.cpp
    src/encode/VkVaEncodeInput.h
    src/encode/VkVaEncodeRate.cpp
    src/encode/VkVaEncodeRate.h
    src/encode/VkVaEncodeValidate.cpp
    src/encode/VkVaEncodeValidate.h
    src/encode/VkVaH264Encode.cpp
    src/encode/VkVaH264Encode.h
    src/encode/VkVaH264Syntax.cpp
    src/encode/VkVaH264Syntax.h
    src/encode/VkVaH265Encode.cpp
    src/encode/VkVaH265Encode.h
    src/encode/VkVaH265Syntax.cpp
    src/encode/VkVaH265Syntax.h
)
# The encode packet the translators build: vk_video_encoder's interface, header-only.
target_include_directories(vkvideo-vaapi-encode PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/encode ${VKVA_VA_INCLUDE_DIR} ${VULKAN_HEADERS_INCLUDE_DIR}
    ${CMAKE_SOURCE_DIR}/vk_video_encoder/include)
target_link_libraries(vkvideo-vaapi-encode PUBLIC vkvideo-vaapi-core)
set_target_properties(vkvideo-vaapi-encode PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_compile_options(vkvideo-vaapi-encode PRIVATE ${VKVA_WARNINGS})

# A VA driver module: no "lib" prefix (libva opens <name>_drv_video.so), only the init functions
# exported, and no undefined symbols left for the application's libraries to satisfy.
function(vkva_driver_module target)
    set_target_properties(${target} PROPERTIES
        PREFIX ""
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers
    )
    target_link_options(${target} PRIVATE
        -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/src/vkva_driver.map
        -Wl,--no-undefined
    )
    set_property(TARGET ${target} APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/src/vkva_driver.map)
endfunction()

# The VA configurations of a Vulkan device from what its queries report, device-free.
add_library(vkvideo-vaapi-caps STATIC
    src/vulkan/VkVaCapabilityModel.cpp
    src/vulkan/VkVaCapabilityModel.h
)
target_include_directories(vkvideo-vaapi-caps PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan ${VKVA_VA_INCLUDE_DIR} ${VULKAN_HEADERS_INCLUDE_DIR})
target_link_libraries(vkvideo-vaapi-caps PUBLIC vkvideo-vaapi-core)
set_target_properties(vkvideo-vaapi-caps PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_compile_options(vkvideo-vaapi-caps PRIVATE ${VKVA_WARNINGS})

# vulkan_drv_video.so, the VA driver on Vulkan Video: the core over the decode device and decode
# contexts of the decoder library, which it links statically. It needs the decoder (BUILD_DECODER).
if(TARGET ${VULKAN_VIDEO_DECODER_STATIC_LIB})
    # The device and the backend: one library the driver and its device tools link.
    add_library(vkvideo-vaapi-vulkan STATIC
        src/vulkan/VkVaDevice.cpp
        src/vulkan/VkVaDevice.h
        src/vulkan/VkVaVulkanBackend.cpp
        src/vulkan/VkVaVulkanBackend.h
    )
    target_include_directories(vkvideo-vaapi-vulkan PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/vulkan
        ${VK_VIDEO_DECODER_LIBS_SOURCE_ROOT}
        ${VK_VIDEO_DECODER_LIBS_INCLUDE_ROOT}
        ${VK_VIDEO_COMMON_LIBS_SOURCE_ROOT}
        ${VULKAN_VIDEO_APIS_INCLUDE}
        ${VULKAN_VIDEO_APIS_INCLUDE}/vulkan
        ${VULKAN_VIDEO_APIS_INCLUDE}/nvidia_utils/vulkan
        ${VULKAN_VIDEO_PARSER_INCLUDE}
    )
    target_compile_definitions(vkvideo-vaapi-vulkan PUBLIC VK_NO_PROTOTYPES)
    target_link_libraries(vkvideo-vaapi-vulkan PUBLIC
        vkvideo-vaapi-core vkvideo-vaapi-decode vkvideo-vaapi-caps ${VULKAN_VIDEO_DECODER_STATIC_LIB})
    set_target_properties(vkvideo-vaapi-vulkan PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
    target_compile_options(vkvideo-vaapi-vulkan PRIVATE ${VKVA_WARNINGS})

    # The encode context of vk_video_encoder (VkVideoEncodeContext.h), which encodes the translators'
    # packets: on the decoder library's VkCodecUtils, with the image pool that library leaves out.
    add_library(vkvideo-encode-context STATIC
        ${CMAKE_SOURCE_DIR}/vk_video_encoder/include/vkvideo_encoder/VkVideoEncodeContext.h
        ${CMAKE_SOURCE_DIR}/vk_video_encoder/libs/VkVideoEncodeContext/VkVideoEncodeContext.cpp
        ${VK_VIDEO_COMMON_LIBS_SOURCE_ROOT}/VkCodecUtils/VulkanVideoImagePool.cpp
    )
    target_include_directories(vkvideo-encode-context PUBLIC
        ${CMAKE_SOURCE_DIR}/vk_video_encoder/include
        ${VK_VIDEO_COMMON_LIBS_SOURCE_ROOT}
        ${VULKAN_VIDEO_APIS_INCLUDE}
        ${VULKAN_VIDEO_APIS_INCLUDE}/vulkan
        ${VULKAN_VIDEO_APIS_INCLUDE}/nvidia_utils/vulkan
    )
    target_compile_definitions(vkvideo-encode-context PUBLIC VK_NO_PROTOTYPES)
    target_link_libraries(vkvideo-encode-context PUBLIC ${VULKAN_VIDEO_DECODER_STATIC_LIB} vkvideo-dpb)
    set_target_properties(vkvideo-encode-context PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
    target_compile_options(vkvideo-encode-context PRIVATE ${VKVA_WARNINGS})

    # The encode side of the device backend (src/encode/VkVaEncodeSession.h): the device's encode
    # probes and one session per VA encode context, over the translators and the encode context.
    add_library(vkvideo-vaapi-encode-device STATIC
        src/encode/VkVaEncodeSession.cpp
        src/encode/VkVaEncodeSession.h
        src/encode/VkVaEncodeTranslator.h
    )
    target_link_libraries(vkvideo-vaapi-encode-device PUBLIC vkvideo-vaapi-encode vkvideo-encode-context)
    set_target_properties(vkvideo-vaapi-encode-device PROPERTIES
        POSITION_INDEPENDENT_CODE ON
        CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON
    )
    target_compile_options(vkvideo-vaapi-encode-device PRIVATE ${VKVA_WARNINGS})
    target_link_libraries(vkvideo-vaapi-vulkan PUBLIC vkvideo-vaapi-encode-device)

    add_library(vulkan_drv_video MODULE src/vulkan/VkVaVulkanDriver.cpp)
    target_link_libraries(vulkan_drv_video PRIVATE vkvideo-vaapi-vulkan)
    target_compile_options(vulkan_drv_video PRIVATE ${VKVA_WARNINGS})
    vkva_driver_module(vulkan_drv_video)
    # libva dlcloses the driver at vaTerminate: the device cache (VkVaDevice.h) stays loaded.
    target_link_options(vulkan_drv_video PRIVATE -Wl,-z,nodelete)

else()
    message(STATUS "VA-API driver: vulkan_drv_video needs the decoder library (BUILD_DECODER); the driver is not built")
endif()
