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

# The VA-API driver on Vulkan Video, against the libva headers (cmake/VkVaLibva.cmake).
include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/VkVaLibva.cmake)
if(NOT VKVA_LIBVA_USABLE)
    return()
endif()

set(VKVA_WARNINGS -Wall -Wextra)

# The drivers and tools load every library they use from the system: no RUNPATH in what installs
# (cmake/LinuxSettings.cmake sets one for the samples), and no DT_NEEDED entry for a library they do
# not call (the tree links the Vulkan loader into every target; the driver dlopens it).
set(CMAKE_INSTALL_RPATH "")
add_link_options(-Wl,--as-needed)

# Where `cmake --install` puts the drivers: libva's driver directory (pkg-config's libva driverdir) when
# it lies under CMAKE_INSTALL_PREFIX, as it does for a /usr prefix, otherwise <libdir>/dri under the
# prefix. A relative value is relative to the prefix.
include(GNUInstallDirs)
set(VKVA_DRIVER_INSTALL_DIR_DEFAULT "${CMAKE_INSTALL_LIBDIR}/dri")
if(PKG_CONFIG_FOUND AND VKVA_LIBVA_FOUND)
    pkg_get_variable(VKVA_LIBVA_DRIVERDIR libva driverdir)
    string(LENGTH "${CMAKE_INSTALL_PREFIX}/" VKVA_PREFIX_LENGTH)
    string(SUBSTRING "${VKVA_LIBVA_DRIVERDIR}" 0 ${VKVA_PREFIX_LENGTH} VKVA_DRIVERDIR_HEAD)
    if(VKVA_DRIVERDIR_HEAD STREQUAL "${CMAKE_INSTALL_PREFIX}/")
        string(SUBSTRING "${VKVA_LIBVA_DRIVERDIR}" ${VKVA_PREFIX_LENGTH} -1 VKVA_DRIVER_INSTALL_DIR_DEFAULT)
    endif()
endif()
set(VKVA_DRIVER_INSTALL_DIR "${VKVA_DRIVER_INSTALL_DIR_DEFAULT}" CACHE PATH
    "VA driver install directory: libva's driverdir under the prefix, else <libdir>/dri")
message(STATUS "VA-API driver: installs into ${VKVA_DRIVER_INSTALL_DIR}")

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
    src/core/VkVaDmaBuf.cpp
    src/core/VkVaDmaBuf.h
    src/core/VkVaDriver.cpp
    src/core/VkVaDriver.h
    src/core/VkVaEglFormats.cpp
    src/core/VkVaEglFormats.h
    src/core/VkVaEnumBits.h
    src/core/VkVaLruCache.h
    src/core/VkVaObjects.h
    src/core/VkVaPixelLayout.cpp
    src/core/VkVaPixelLayout.h
    src/core/VkVaVideoFormat.h
    src/core/VkVaVideoProc.cpp
    src/core/VkVaVideoProc.h
)
target_include_directories(vkvideo-vaapi-core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src/core ${CMAKE_CURRENT_SOURCE_DIR}/include ${VKVA_VA_INCLUDE_DIR})
target_link_libraries(vkvideo-vaapi-core PUBLIC vkvideo-vaapi-trace ${CMAKE_DL_LIBS})
set_target_properties(vkvideo-vaapi-core PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)
target_compile_options(vkvideo-vaapi-core PRIVATE ${VKVA_WARNINGS})
# The private attribute VKVA_CONFIG_ATTRIB_SHARED_SURFACE_SYNC (include/va_vulkan.h), with which a client
# such as Chromium chooses how a decode into a shared surface completes. Off: the driver neither reports
# nor takes it, and such a decode completes before vaEndPicture returns.
option(VKVA_SHARED_SURFACE_SYNC "VA driver: offer the shared-surface sync attribute (va_vulkan.h)" ON)
target_compile_definitions(vkvideo-vaapi-core PUBLIC VKVA_SHARED_SURFACE_SYNC=$<BOOL:${VKVA_SHARED_SURFACE_SYNC}>)
# The private attribute VKVA_CONFIG_ATTRIB_ENCODE_SYNC (include/va_vulkan.h), which tells a client such as
# Chromium that it may wait for an encode on a thread of its own, outside its VA lock. Off: the encode
# entries do not report it, and vaCreateConfig refuses it.
option(VKVA_ENCODE_SYNC "VA driver: offer the encode-sync attribute (va_vulkan.h)" ON)
target_compile_definitions(vkvideo-vaapi-core PUBLIC VKVA_ENCODE_SYNC=$<BOOL:${VKVA_ENCODE_SYNC}>)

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
# src/core for VkVaVideoFormat.h, header-only.
target_include_directories(vkvideo-vaapi-decode PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/decode ${CMAKE_CURRENT_SOURCE_DIR}/src/core ${VKVA_VA_INCLUDE_DIR}
    ${VULKAN_HEADERS_INCLUDE_DIR})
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
    install(TARGETS vulkan_drv_video LIBRARY DESTINATION ${VKVA_DRIVER_INSTALL_DIR} COMPONENT driver)
elseif(VKVA_DRIVER_ONLY)
    message(FATAL_ERROR "VA-API driver: vulkan_drv_video needs the decoder library (${VULKAN_VIDEO_DECODER_STATIC_LIB}), which this configuration does not build")
else()
    message(STATUS "VA-API driver: vulkan_drv_video needs the decoder library (BUILD_DECODER); the driver is not built")
endif()
