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

# The capture driver, the tools and the tests come with BUILD_TESTS, and always in a driver-only build,
# which turns BUILD_TESTS off for the rest of the tree.
if(BUILD_TESTS OR VKVA_DRIVER_ONLY)
    set(VKVA_BUILD_TESTS ON)
else()
    set(VKVA_BUILD_TESTS OFF)
endif()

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
# The tools are commands, as libva-utils' vainfo is.
set(VKVA_TOOLS_INSTALL_DIR "${CMAKE_INSTALL_BINDIR}" CACHE PATH "Install directory of the VA driver's tools (vkva-*)")
message(STATUS "VA-API driver: installs into ${VKVA_DRIVER_INSTALL_DIR}, tools into ${VKVA_TOOLS_INSTALL_DIR}")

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
    option(VKVA_EXPERIMENTAL_OPAQUE_FD "Build the opt-in Linux Vulkan image handoff experiment" OFF)
    target_compile_definitions(vkvideo-vaapi-vulkan PUBLIC
        VKVA_EXPERIMENTAL_OPAQUE_FD=$<BOOL:${VKVA_EXPERIMENTAL_OPAQUE_FD}>)
    if(VKVA_EXPERIMENTAL_OPAQUE_FD)
        target_sources(vkvideo-vaapi-vulkan PRIVATE src/vulkan/VkVaOpaqueFd.cpp)
    endif()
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

    if(VKVA_BUILD_TESTS)
        # The probe and VA capabilities of a GPU, for the capability test's recorded devices. Opens
        # the GPU: run by hand.
        add_executable(vkva-device-probe tests/caps/vkva_device_probe.cpp)
        target_link_libraries(vkva-device-probe PRIVATE vkvideo-vaapi-vulkan)
        target_compile_options(vkva-device-probe PRIVATE ${VKVA_WARNINGS})

        # FFmpeg's VA decode through vulkan_drv_video.so against its software decoder, frame by frame,
        # on samples of the four codecs (tests/gpu/vkva_ffmpeg_decode.sh). Skipped without an FFmpeg
        # with VA-API, the samples (VVS_DECODE_SAMPLES_ROOT) or a render node the driver takes.
        add_test(NAME VaapiFfmpegDecode
                 COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/vkva_ffmpeg_decode.sh
                         --drivers ${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers --out ${CMAKE_CURRENT_BINARY_DIR}/vaapi-ffmpeg-decode
                         video/avc/clip-a.h264 video/avc/clip-c.h264 video/hevc/clip-d.h265 video/hevc/LTRPSPS_A_Qualcomm_1.h265
                         video/av1/av1-176x144-main-basic-8.ivf video/av1/av1-176x144-main-basic-10.ivf
                         video/av1/av1-352x288-main-filmgrain-8.ivf video/vp9/vp9-352x288-quant-26.ivf
                         video/vp9/vp9-320x240-10bits.ivf)
        set_tests_properties(VaapiFfmpegDecode PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77)

        # GStreamer's own VA decoders (gst-plugins-bad "va") through vulkan_drv_video.so against FFmpeg's
        # software decoder, frame by frame, on the same samples (tests/gpu/vkva_gst_decode.sh): a second
        # VA client with its own parsers, DPB and surface pools. Skipped without GStreamer and its va plugin.
        add_test(NAME VaapiGstDecode
                 COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/vkva_gst_decode.sh
                         --drivers ${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers --out ${CMAKE_CURRENT_BINARY_DIR}/vaapi-gst-decode
                         video/avc/clip-a.h264 video/avc/clip-c.h264 video/hevc/clip-d.h265 video/hevc/LTRPSPS_A_Qualcomm_1.h265
                         video/av1/av1-176x144-main-basic-8.ivf video/av1/av1-176x144-main-basic-10.ivf
                         video/av1/av1-352x288-main-filmgrain-8.ivf video/vp9/vp9-352x288-quant-26.ivf
                         video/vp9/vp9-320x240-10bits.ivf)
        set_tests_properties(VaapiGstDecode PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77)

        # Both comparisons on a stream of each format the samples do not have, which the run codes with FFmpeg's
        # libx264 and libx265 (tests/gpu/vkva_format_streams.sh): 10-bit H.264, and H.265 in 12-bit 4:2:0, 4:2:2 and
        # 4:4:4. A format that the device, the client or FFmpeg's encoders do not have is skipped.
        add_test(NAME VaapiFfmpegFormats
                 COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/vkva_ffmpeg_decode.sh
                         --drivers ${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers --out ${CMAKE_CURRENT_BINARY_DIR}/vaapi-ffmpeg-formats
                         --formats)
        add_test(NAME VaapiGstFormats
                 COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/vkva_gst_decode.sh
                         --drivers ${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers --out ${CMAKE_CURRENT_BINARY_DIR}/vaapi-gst-formats
                         --formats)
        set_tests_properties(VaapiFfmpegFormats VaapiGstFormats PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77)

        # FFmpeg's VA encoders through vulkan_drv_video.so in every input layout, each stream decoded in software and
        # compared with its input (tests/gpu/vkva_ffmpeg_encode.sh).
        add_test(NAME VaapiFfmpegEncode
                 COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/vkva_ffmpeg_encode.sh
                         --drivers ${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers --out ${CMAKE_CURRENT_BINARY_DIR}/vaapi-ffmpeg-encode)
        set_tests_properties(VaapiFfmpegEncode PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77)

        # GStreamer's own VA encoders through vulkan_drv_video.so in every input format they and the driver have, with
        # the same checks (tests/gpu/vkva_gst_encode.sh).
        add_test(NAME VaapiGstEncode
                 COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/vkva_gst_encode.sh
                         --drivers ${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers --out ${CMAKE_CURRENT_BINARY_DIR}/vaapi-gst-encode)
        set_tests_properties(VaapiGstEncode PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77)

        # vaPutImage and vaGetImage: FFmpeg's hwupload and hwdownload of testsrc2 frames in every pixel layout
        # FFmpeg and the device have, at sizes with and without the rows the driver adds to a surface
        # (tests/gpu/vkva_ffmpeg_upload.sh).
        add_test(NAME VaapiFfmpegUpload
                 COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/vkva_ffmpeg_upload.sh
                         --drivers ${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers --out ${CMAKE_CURRENT_BINARY_DIR}/vaapi-ffmpeg-upload)
        set_tests_properties(VaapiFfmpegUpload PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77)

        # Video processing: FFmpeg's scale_vaapi of every pixel layout FFmpeg and the device have, against swscale's
        # conversion of the same frames (tests/gpu/vkva_ffmpeg_process.sh).
        add_test(NAME VaapiFfmpegProcess
                 COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/vkva_ffmpeg_process.sh
                         --drivers ${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers --out ${CMAKE_CURRENT_BINARY_DIR}/vaapi-ffmpeg-process)
        set_tests_properties(VaapiFfmpegProcess PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77)

        # A linear NV12 dma-buf from GBM imported with VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME (the descriptor
        # Chromium sends a driver it does not know) and read back twice (tests/gpu/vkva_linear_import.cpp).
        # Built where libva, libva-drm and GBM are installed.
        find_path(VKVA_GBM_INCLUDE_DIR gbm.h)
        find_library(VKVA_GBM_LIBRARY gbm)
        find_library(VKVA_VA_LIBRARY va)
        find_library(VKVA_VA_DRM_LIBRARY va-drm)
        if(VKVA_GBM_INCLUDE_DIR AND VKVA_GBM_LIBRARY AND VKVA_VA_LIBRARY AND VKVA_VA_DRM_LIBRARY)
            add_executable(vkva-linear-import tests/gpu/vkva_linear_import.cpp)
            target_include_directories(vkva-linear-import PRIVATE ${VKVA_GBM_INCLUDE_DIR} ${VKVA_VA_INCLUDE_DIR})
            target_link_libraries(vkva-linear-import PRIVATE ${VKVA_GBM_LIBRARY} ${VKVA_VA_DRM_LIBRARY} ${VKVA_VA_LIBRARY})
            target_compile_options(vkva-linear-import PRIVATE ${VKVA_WARNINGS})
            add_test(NAME VaapiLinearImport COMMAND vkva-linear-import auto)
            set_tests_properties(VaapiLinearImport PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77
                                 ENVIRONMENT "LIBVA_DRIVER_NAME=vulkan;LIBVA_DRIVERS_PATH=${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers")
        endif()

        if(VKVA_EXPERIMENTAL_OPAQUE_FD AND VKVA_VA_LIBRARY AND VKVA_VA_DRM_LIBRARY)
            # Separate test consumer, also loadable by Chromium's optional decode_test patch.
            add_library(vkva-opaque-reader SHARED tests/opaque/vkva_opaque_reader.cpp)
            target_include_directories(vkva-opaque-reader PUBLIC include tests/opaque ${VULKAN_HEADERS_INCLUDE_DIR})
            target_link_libraries(vkva-opaque-reader PRIVATE vulkan)
            target_compile_options(vkva-opaque-reader PRIVATE ${VKVA_WARNINGS})
            add_executable(vkva-opaque-roundtrip tests/opaque/vkva_opaque_roundtrip.cpp)
            target_include_directories(vkva-opaque-roundtrip PRIVATE ${VKVA_VA_INCLUDE_DIR})
            target_link_libraries(vkva-opaque-roundtrip PRIVATE vkva-opaque-reader ${VKVA_VA_DRM_LIBRARY} ${VKVA_VA_LIBRARY})
            target_compile_options(vkva-opaque-roundtrip PRIVATE ${VKVA_WARNINGS})
        endif()

        # VA-owned surfaces on a device without dma-buf sharing. No GBM or display server is needed.
        if(VKVA_VA_LIBRARY AND VKVA_VA_DRM_LIBRARY)
            add_executable(vkva-private-surfaces tests/gpu/vkva_private_surfaces.cpp)
            target_include_directories(vkva-private-surfaces PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${VKVA_VA_INCLUDE_DIR})
            target_link_libraries(vkva-private-surfaces PRIVATE ${VKVA_VA_DRM_LIBRARY} ${VKVA_VA_LIBRARY})
            target_compile_options(vkva-private-surfaces PRIVATE ${VKVA_WARNINGS})
            add_test(NAME VaapiPrivateSurfaces COMMAND vkva-private-surfaces auto)
            set_tests_properties(VaapiPrivateSurfaces PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77
                                 ENVIRONMENT "LIBVA_DRIVER_NAME=vulkan;LIBVA_DRIVERS_PATH=${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers")
        endif()

        # The rectangles of video processing in every surface format, sample by sample (tests/gpu/vkva_proc_regions.cpp).
        if(VKVA_VA_LIBRARY AND VKVA_VA_DRM_LIBRARY)
            add_executable(vkva-proc-regions tests/gpu/vkva_proc_regions.cpp)
            target_include_directories(vkva-proc-regions PRIVATE ${VKVA_VA_INCLUDE_DIR})
            target_link_libraries(vkva-proc-regions PRIVATE ${VKVA_VA_DRM_LIBRARY} ${VKVA_VA_LIBRARY})
            target_compile_options(vkva-proc-regions PRIVATE ${VKVA_WARNINGS})
            add_test(NAME VaapiVideoProcRegions COMMAND vkva-proc-regions auto)
            set_tests_properties(VaapiVideoProcRegions PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77
                                 ENVIRONMENT "LIBVA_DRIVER_NAME=vulkan;LIBVA_DRIVERS_PATH=${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers")
        endif()

        # Exported surfaces imported again and decoded into, as Chromium does when a stream changes its profile
        # (tests/gpu/vkva_reimport.cpp).
        if(VKVA_VA_LIBRARY AND VKVA_VA_DRM_LIBRARY)
            add_executable(vkva-reimport tests/gpu/vkva_reimport.cpp)
            target_include_directories(vkva-reimport PRIVATE ${VKVA_VA_INCLUDE_DIR})
            target_link_libraries(vkva-reimport PRIVATE ${VKVA_VA_DRM_LIBRARY} ${VKVA_VA_LIBRARY})
            target_compile_options(vkva-reimport PRIVATE ${VKVA_WARNINGS})
            add_test(NAME VaapiReimport COMMAND vkva-reimport auto)
            set_tests_properties(VaapiReimport PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77
                                 ENVIRONMENT "LIBVA_DRIVER_NAME=vulkan;LIBVA_DRIVERS_PATH=${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers")
        endif()

        # The planes of an exported surface read through the EGL of the same GPU, under the DRM formats the export names
        # them with (tests/gpu/vkva_egl_export.cpp). Built where libva, libva-drm and EGL are installed.
        find_path(VKVA_EGL_INCLUDE_DIR EGL/egl.h)
        find_library(VKVA_EGL_LIBRARY EGL)
        if(VKVA_EGL_INCLUDE_DIR AND VKVA_EGL_LIBRARY AND VKVA_VA_LIBRARY AND VKVA_VA_DRM_LIBRARY)
            add_executable(vkva-egl-export tests/gpu/vkva_egl_export.cpp)
            target_include_directories(vkva-egl-export PRIVATE ${VKVA_EGL_INCLUDE_DIR} ${VKVA_VA_INCLUDE_DIR})
            target_link_libraries(vkva-egl-export PRIVATE ${VKVA_EGL_LIBRARY} ${VKVA_VA_DRM_LIBRARY} ${VKVA_VA_LIBRARY})
            target_compile_options(vkva-egl-export PRIVATE ${VKVA_WARNINGS})
            add_test(NAME VaapiEglExport COMMAND vkva-egl-export auto)
            set_tests_properties(VaapiEglExport PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77
                                 ENVIRONMENT "LIBVA_DRIVER_NAME=vulkan;LIBVA_DRIVERS_PATH=${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers")
        endif()

        # The shared-surface sync attribute (include/va_vulkan.h) through libva on the GPU: every decode profile
        # reports END_PICTURE and CLIENT, takes each reported mode, and refuses two (tests/gpu/vkva_shared_sync.cpp).
        if(VKVA_SHARED_SURFACE_SYNC AND VKVA_VA_LIBRARY AND VKVA_VA_DRM_LIBRARY)
            add_executable(vkva-shared-sync tests/gpu/vkva_shared_sync.cpp)
            target_include_directories(vkva-shared-sync PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include ${VKVA_VA_INCLUDE_DIR})
            target_link_libraries(vkva-shared-sync PRIVATE ${VKVA_VA_DRM_LIBRARY} ${VKVA_VA_LIBRARY})
            target_compile_options(vkva-shared-sync PRIVATE ${VKVA_WARNINGS})
            add_test(NAME VaapiSharedSurfaceSync COMMAND vkva-shared-sync auto)
            set_tests_properties(VaapiSharedSurfaceSync PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77
                                 ENVIRONMENT "LIBVA_DRIVER_NAME=vulkan;LIBVA_DRIVERS_PATH=${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers")
        endif()

        # Rolling intra refresh by rows (VAEncMiscParameterTypeRIR), H.264 and H.265, checked by recovery: a decoder
        # that joins without the IDR picture recovers once a cycle has refreshed every row, against a control without
        # refresh (tests/gpu/vkva_rir_encode.cpp, tests/gpu/vkva_rir_check.sh). The client takes any VA driver.
        if(VKVA_VA_LIBRARY AND VKVA_VA_DRM_LIBRARY)
            add_executable(vkva-rir-encode tests/gpu/vkva_rir_encode.cpp)
            target_include_directories(vkva-rir-encode PRIVATE ${VKVA_VA_INCLUDE_DIR})
            target_link_libraries(vkva-rir-encode PRIVATE ${VKVA_VA_DRM_LIBRARY} ${VKVA_VA_LIBRARY})
            target_compile_options(vkva-rir-encode PRIVATE ${VKVA_WARNINGS})
            # The render node the check encodes on. auto is the first one that encodes with rolling intra refresh.
            set(VKVA_TEST_RENDER_NODE "auto" CACHE STRING "Render node the VA rolling intra refresh test encodes on, or auto")
            add_test(NAME VaapiRollingIntraRefresh
                     COMMAND ${CMAKE_CURRENT_SOURCE_DIR}/tests/gpu/vkva_rir_check.sh --encoder $<TARGET_FILE:vkva-rir-encode>
                             --device ${VKVA_TEST_RENDER_NODE} --source testsrc --size 352x288
                             --out ${CMAKE_CURRENT_BINARY_DIR}/vaapi-rir)
            set_tests_properties(VaapiRollingIntraRefresh PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77
                                 ENVIRONMENT "LIBVA_DRIVER_NAME=vulkan;LIBVA_DRIVERS_PATH=${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers")
        endif()

        # A VA encode client with temporal layers in the dyadic pattern, rate control per layer and packed headers
        # (tests/gpu/vkva_layers_encode.cpp), for any VA driver.
        if(VKVA_VA_LIBRARY AND VKVA_VA_DRM_LIBRARY)
            add_executable(vkva-layers-encode tests/gpu/vkva_layers_encode.cpp)
            target_include_directories(vkva-layers-encode PRIVATE ${VKVA_VA_INCLUDE_DIR})
            target_link_libraries(vkva-layers-encode PRIVATE ${VKVA_VA_DRM_LIBRARY} ${VKVA_VA_LIBRARY})
            target_compile_options(vkva-layers-encode PRIVATE ${VKVA_WARNINGS})
        endif()

        # vaInitialize and the configuration queries start no thread; the first surface creates the VkDevice, and no
        # thread is left when the process exits, also when an exit handler closes the display. A process can end with
        # the display open, and a forked child does not get its parent's VkDevice (tests/gpu/vkva_init_threads.cpp).
        # Chromium's GPU sandbox needs a single-threaded process. Mesa's shader cache on disk starts a thread with the
        # Vulkan instance: off here.
        if(VKVA_VA_LIBRARY AND VKVA_VA_DRM_LIBRARY)
            add_executable(vkva-init-threads tests/gpu/vkva_init_threads.cpp)
            target_include_directories(vkva-init-threads PRIVATE ${VKVA_VA_INCLUDE_DIR})
            target_link_libraries(vkva-init-threads PRIVATE ${VKVA_VA_DRM_LIBRARY} ${VKVA_VA_LIBRARY})
            target_compile_options(vkva-init-threads PRIVATE ${VKVA_WARNINGS})
            add_test(NAME VaapiInitThreads COMMAND vkva-init-threads auto)
            add_test(NAME VaapiExitLateClose COMMAND vkva-init-threads auto late)
            add_test(NAME VaapiExitOpenDisplay COMMAND vkva-init-threads auto open)
            add_test(NAME VaapiForkedChild COMMAND vkva-init-threads auto fork)
            add_test(NAME VaapiExitDuringUpload COMMAND vkva-init-threads auto upload)
            set_tests_properties(VaapiInitThreads VaapiExitLateClose VaapiExitOpenDisplay VaapiForkedChild VaapiExitDuringUpload
                                 PROPERTIES LABELS "gpu" SKIP_RETURN_CODE 77
                                 ENVIRONMENT "LIBVA_DRIVER_NAME=vulkan;LIBVA_DRIVERS_PATH=${CMAKE_BINARY_DIR}/vk_video_vaapi/drivers;MESA_SHADER_CACHE_DISABLE=true")
        endif()

        # A VA encode capture encoded on a GPU through the encode context, as a stream for the
        # reference decoders. Opens the GPU: run by hand.
        add_executable(vkva-encode-device tests/encode/vkva_encode_device.cpp)
        target_link_libraries(vkva-encode-device PRIVATE vkvideo-encode-context vkvideo-vaapi-encode vkvideo-vaapi-trace)
        target_compile_options(vkva-encode-device PRIVATE ${VKVA_WARNINGS})

        install(TARGETS vkva-device-probe vkva-encode-device RUNTIME DESTINATION ${VKVA_TOOLS_INSTALL_DIR} COMPONENT tools)
    endif()
elseif(VKVA_DRIVER_ONLY)
    message(FATAL_ERROR "VA-API driver: vulkan_drv_video needs the decoder library (${VULKAN_VIDEO_DECODER_STATIC_LIB}), which this configuration does not build")
else()
    message(STATUS "VA-API driver: vulkan_drv_video needs the decoder library (BUILD_DECODER); only the capture driver is built")
endif()

if(VKVA_BUILD_TESTS)
    # The device-free capture driver (tests/capture/VkVaCaptureDriver.cpp).
    add_library(vulkan_capture_drv_video MODULE tests/capture/VkVaCaptureDriver.cpp)
    target_include_directories(vulkan_capture_drv_video PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/encode)
    target_link_libraries(vulkan_capture_drv_video PRIVATE vkvideo-vaapi-core vkvideo-vaapi-encode)
    target_compile_options(vulkan_capture_drv_video PRIVATE ${VKVA_WARNINGS})
    vkva_driver_module(vulkan_capture_drv_video)

    # The core's snapshot of a ROI misc parameter at vaRenderPicture, through the capture driver's entry
    # points with no libva and no device: the client's buffer unchanged, each picture's regions in its
    # record, the refusals at render.
    add_executable(vkva-roi-core-test tests/capture/vkva_roi_core_test.cpp tests/capture/VkVaCaptureDriver.cpp)
    target_include_directories(vkva-roi-core-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/encode)
    target_link_libraries(vkva-roi-core-test PRIVATE vkvideo-vaapi-core vkvideo-vaapi-encode vkvideo-vaapi-trace)
    target_compile_options(vkva-roi-core-test PRIVATE ${VKVA_WARNINGS})
    add_test(NAME VaapiCoreRoi COMMAND vkva-roi-core-test ${CMAKE_CURRENT_BINARY_DIR}/roi-capture)
    set_tests_properties(VaapiCoreRoi PROPERTIES LABELS "device-free")

    # The import cache and image pool of destroyed linear imports, device-free: key matching on every field,
    # the LRU and its evictions, Chromium's buffer rotations, open and close, and parks and takes from several
    # threads.
    find_package(Threads REQUIRED)
    add_executable(vkva-import-cache-test tests/capture/vkva_import_cache_test.cpp)
    target_link_libraries(vkva-import-cache-test PRIVATE vkvideo-vaapi-core Threads::Threads)
    target_compile_options(vkva-import-cache-test PRIVATE ${VKVA_WARNINGS})
    add_test(NAME VaapiImportCache COMMAND vkva-import-cache-test)
    set_tests_properties(VaapiImportCache PROPERTIES LABELS "device-free")

    # The dma-bufs a device exported and the image an import's descriptor stands for, device-free: both descriptors, of
    # the driver's own exports and of other buffers, and every refusal.
    add_executable(vkva-dmabuf-test tests/capture/vkva_dmabuf_test.cpp)
    target_link_libraries(vkva-dmabuf-test PRIVATE vkvideo-vaapi-core Threads::Threads)
    target_compile_options(vkva-dmabuf-test PRIVATE ${VKVA_WARNINGS})
    add_test(NAME VaapiDmaBufImports COMMAND vkva-dmabuf-test)
    set_tests_properties(VaapiDmaBufImports PROPERTIES LABELS "device-free")

    # The capture format, device-free: every record kind round-trips; truncation and damage are errors.
    add_executable(vkva-trace-test tests/trace/vkva_trace_test.cpp)
    target_link_libraries(vkva-trace-test PRIVATE vkvideo-vaapi-trace)
    target_compile_options(vkva-trace-test PRIVATE ${VKVA_WARNINGS})
    add_test(NAME VaapiTraceFormat COMMAND vkva-trace-test ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(VaapiTraceFormat PROPERTIES LABELS "device-free")

    # The reference-state builders on VA parameters written in the test, device-free.
    add_executable(vkva-references-test tests/references/vkva_references_test.cpp)
    target_link_libraries(vkva-references-test PRIVATE vkvideo-vaapi-decode)
    target_compile_options(vkva-references-test PRIVATE ${VKVA_WARNINGS})
    add_test(NAME VaapiReferences COMMAND vkva-references-test)
    set_tests_properties(VaapiReferences PROPERTIES LABELS "device-free")

    # Replays a capture through the reference-state builders and the slot mapper: text per picture.
    add_executable(vkva-references-replay tests/references/vkva_references_replay.cpp)
    target_link_libraries(vkva-references-replay PRIVATE vkvideo-vaapi-decode vkvideo-vaapi-trace)
    target_compile_options(vkva-references-replay PRIVATE ${VKVA_WARNINGS})

    # The packet trace of a capture, in the format the parser's packets are traced in
    # (vkvideo_packet/PacketTrace.h), so the two producers' packets of one stream compare line by line.
    add_executable(vkva-packet-trace tests/references/vkva_packet_trace.cpp)
    target_link_libraries(vkva-packet-trace PRIVATE vkvideo-vaapi-decode vkvideo-vaapi-trace vkvideo-packet)
    target_compile_options(vkva-packet-trace PRIVATE ${VKVA_WARNINGS})

    # Whether dma-buf readers on a GPU wait for an attached write fence (tests/interop/): run by hand on
    # a GPU, so no CTest. Built where EGL and the Vulkan loader are installed.
    find_path(VKVA_EGL_INCLUDE_DIR EGL/egl.h)
    find_library(VKVA_EGL_LIBRARY EGL)
    find_library(VKVA_VULKAN_LIBRARY vulkan)
    if(VKVA_EGL_INCLUDE_DIR AND VKVA_EGL_LIBRARY AND VKVA_VULKAN_LIBRARY)
        add_executable(vkva-implicit-sync-probe tests/interop/vkva_implicit_sync_probe.cpp)
        target_include_directories(vkva-implicit-sync-probe PRIVATE ${VKVA_EGL_INCLUDE_DIR} ${VULKAN_HEADERS_INCLUDE_DIR})
        target_link_libraries(vkva-implicit-sync-probe PRIVATE ${VKVA_EGL_LIBRARY} ${VKVA_VULKAN_LIBRARY})
        target_compile_options(vkva-implicit-sync-probe PRIVATE ${VKVA_WARNINGS} -Wno-missing-field-initializers)
    endif()

    # VA encode configurations from Vulkan encode probes, device-free: the recorded RTX 5080 and
    # narrower devices.
    add_executable(vkva-encode-caps-test tests/encode/vkva_encode_caps_test.cpp)
    target_include_directories(vkva-encode-caps-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/encode)
    target_link_libraries(vkva-encode-caps-test PRIVATE vkvideo-vaapi-encode)
    target_compile_options(vkva-encode-caps-test PRIVATE ${VKVA_WARNINGS})
    add_test(NAME VaapiEncodeCaps COMMAND vkva-encode-caps-test)
    set_tests_properties(VaapiEncodeCaps PROPERTIES LABELS "device-free")
    # The VA configurations of recorded GPU probes, device-free: each probe of tests/caps/devices
    # against its golden capabilities, the text form, and constructed probes.
    add_executable(vkva-capability-test tests/caps/vkva_capability_test.cpp)
    target_link_libraries(vkva-capability-test PRIVATE vkvideo-vaapi-caps vkvideo-vaapi-decode)
    target_compile_options(vkva-capability-test PRIVATE ${VKVA_WARNINGS})
    add_test(NAME VaapiCapabilities COMMAND vkva-capability-test ${CMAKE_CURRENT_SOURCE_DIR}/tests/caps/devices)
    set_tests_properties(VaapiCapabilities PROPERTIES LABELS "device-free")

    # The pixel layouts of surfaces and images, and the copies between them, on the CPU.
    add_executable(vkva-pixel-layout-test tests/capture/vkva_pixel_layout_test.cpp)
    target_link_libraries(vkva-pixel-layout-test PRIVATE vkvideo-vaapi-core)
    target_compile_options(vkva-pixel-layout-test PRIVATE ${VKVA_WARNINGS})
    add_test(NAME VaapiPixelLayouts COMMAND vkva-pixel-layout-test)
    set_tests_properties(VaapiPixelLayouts PROPERTIES LABELS "device-free" TIMEOUT 120)

    # The DRM format that names an exported chroma plane, against stand-ins for libEGL.so.1, which lists what the
    # test sets, and for libplacebo. No other program searches their directories. The name of the first one's directory
    # begins like the second library: only the name of a library's own file counts.
    add_library(vkva-fake-egl SHARED tests/egl/vkva_fake_egl.cpp tests/egl/vkva_fake_egl.h)
    set_target_properties(vkva-fake-egl PROPERTIES OUTPUT_NAME EGL SOVERSION 1 CXX_VISIBILITY_PRESET default
                          LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/fake-egl/libplacebo.so.d)
    target_compile_options(vkva-fake-egl PRIVATE ${VKVA_WARNINGS})
    add_library(vkva-fake-placebo SHARED tests/egl/vkva_fake_placebo.cpp)
    set_target_properties(vkva-fake-placebo PROPERTIES OUTPUT_NAME placebo SOVERSION 338 CXX_VISIBILITY_PRESET default
                          LIBRARY_OUTPUT_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/fake-egl)
    target_compile_options(vkva-fake-placebo PRIVATE ${VKVA_WARNINGS})
    add_executable(vkva-egl-formats-test tests/egl/vkva_egl_formats_test.cpp)
    target_link_libraries(vkva-egl-formats-test PRIVATE vkvideo-vaapi-core Threads::Threads)
    target_compile_options(vkva-egl-formats-test PRIVATE ${VKVA_WARNINGS})
    add_dependencies(vkva-egl-formats-test vkva-fake-egl vkva-fake-placebo)
    add_test(NAME VaapiEglFormats
             COMMAND vkva-egl-formats-test $<TARGET_FILE:vkva-fake-egl> $<TARGET_FILE:vkva-fake-placebo>)
    set_tests_properties(VaapiEglFormats PROPERTIES LABELS "device-free")

    # The core's attribute lists with enum fields no enumerator names, through the capture driver's entry
    # points with no libva and no device: unsupported, refused or ignored, and read as their 32 bits.
    add_executable(vkva-core-attrib-test tests/capture/vkva_core_attrib_test.cpp tests/capture/VkVaCaptureDriver.cpp)
    target_include_directories(vkva-core-attrib-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/encode)
    target_link_libraries(vkva-core-attrib-test PRIVATE vkvideo-vaapi-core vkvideo-vaapi-encode)
    target_compile_options(vkva-core-attrib-test PRIVATE ${VKVA_WARNINGS})
    add_test(NAME VaapiCoreAttributes COMMAND vkva-core-attrib-test)
    set_tests_properties(VaapiCoreAttributes PROPERTIES LABELS "device-free")

    # A VA encode capture through the encode translator: the encode trace, the reference state as a
    # decode packet trace and the header-only stream the parser checks it against.
    add_executable(vkva-encode-replay tests/encode/vkva_encode_replay.cpp)
    target_link_libraries(vkva-encode-replay PRIVATE vkvideo-vaapi-encode vkvideo-vaapi-trace vkvideo-packet)
    target_compile_options(vkva-encode-replay PRIVATE ${VKVA_WARNINGS})

    # The final H.264 and H.265 reference lists of a VA decode capture: the oracle for the encode
    # translators' lists.
    add_executable(vkva-decode-lists tests/encode/vkva_decode_lists.cpp)
    target_include_directories(vkva-decode-lists PRIVATE ${VKVA_VA_INCLUDE_DIR})
    target_link_libraries(vkva-decode-lists PRIVATE vkvideo-vaapi-trace)
    target_compile_options(vkva-decode-lists PRIVATE ${VKVA_WARNINGS})

    # The H.264 encode translator on VA parameters and packed headers the test writes, device-free.
    add_executable(vkva-encode-h264-test tests/encode/vkva_encode_h264_test.cpp)
    target_link_libraries(vkva-encode-h264-test PRIVATE vkvideo-vaapi-encode)
    target_compile_options(vkva-encode-h264-test PRIVATE ${VKVA_WARNINGS})
    add_test(NAME VaapiEncodeH264 COMMAND vkva-encode-h264-test)
    set_tests_properties(VaapiEncodeH264 PROPERTIES LABELS "device-free")

    # The H.265 encode translator on VA parameters and packed headers the test writes, device-free.
    add_executable(vkva-encode-h265-test tests/encode/vkva_encode_h265_test.cpp)
    target_link_libraries(vkva-encode-h265-test PRIVATE vkvideo-vaapi-encode)
    target_compile_options(vkva-encode-h265-test PRIVATE ${VKVA_WARNINGS})
    add_test(NAME VaapiEncodeH265 COMMAND vkva-encode-h265-test)
    set_tests_properties(VaapiEncodeH265 PROPERTIES LABELS "device-free")

    # The AV1 encode translator on VA parameters and packed OBUs the test writes, device-free.
    add_executable(vkva-encode-av1-test tests/encode/vkva_encode_av1_test.cpp)
    target_link_libraries(vkva-encode-av1-test PRIVATE vkvideo-vaapi-encode)
    target_compile_options(vkva-encode-av1-test PRIVATE ${VKVA_WARNINGS})
    add_test(NAME VaapiEncodeAV1 COMMAND vkva-encode-av1-test)
    set_tests_properties(VaapiEncodeAV1 PROPERTIES LABELS "device-free")

    # The encode translators' fuzz target without libFuzzer (tests/encode/vkva_encode_fuzz.cpp): each
    # codec's seeds (encode contexts of captures, whose every picture the translator must accept) and
    # regressions under tests/encode/fuzz, each with 64 copies a few bytes changed, through the translator
    # and the range check of every accepted packet.
    add_executable(vkva-encode-fuzz-replay tests/encode/vkva_encode_fuzz.cpp)
    target_link_libraries(vkva-encode-fuzz-replay PRIVATE vkvideo-vaapi-encode vkvideo-vaapi-trace)
    target_compile_options(vkva-encode-fuzz-replay PRIVATE ${VKVA_WARNINGS})
    foreach(codec H264 H265 AV1)
        string(TOLOWER ${codec} name)
        file(GLOB encode_fuzz_seeds CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/encode/fuzz/seeds/${name}/*.fuzz)
        file(GLOB encode_fuzz_regressions CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/encode/fuzz/regressions/${name}/*.fuzz)
        add_test(NAME VaapiEncodeFuzzReplay${codec}
                 COMMAND vkva-encode-fuzz-replay --codec ${name} --mutations 64 --seeds ${encode_fuzz_seeds}
                         --regressions ${encode_fuzz_regressions})
        set_tests_properties(VaapiEncodeFuzzReplay${codec} PROPERTIES LABELS "device-free" TIMEOUT 120)
    endforeach()
    # The libFuzzer targets fuzz_vaapi_encode_<codec>, for clang, configured as the parser's
    # fuzz_parser_<codec> are (vk_video_decoder/test/parser-trace/CMakeLists.txt): -DBUILD_FUZZERS=ON with
    # -fsanitize=fuzzer-no-link and the sanitizers in the compile flags.
    if(BUILD_FUZZERS)
        foreach(codec h264 h265 av1)
            add_executable(fuzz_vaapi_encode_${codec} tests/encode/vkva_encode_fuzz.cpp)
            target_compile_definitions(fuzz_vaapi_encode_${codec} PRIVATE VKVA_FUZZ_CODEC="${codec}")
            target_link_libraries(fuzz_vaapi_encode_${codec} PRIVATE vkvideo-vaapi-encode vkvideo-vaapi-trace)
            target_compile_options(fuzz_vaapi_encode_${codec} PRIVATE ${VKVA_WARNINGS})
            target_link_options(fuzz_vaapi_encode_${codec} PRIVATE -fsanitize=fuzzer)
        endforeach()
    endif()

    # Video processing (src/core/VkVaVideoProc.h) through the capture driver's entry points and the core's
    # snapshot and translator, with no libva and no device: the processing configuration, surfaces, queries
    # and pipeline caps, the pipeline buffer snapshot, and the job or refusal of each kind of picture.
    add_executable(vkva-vpp-core-test tests/capture/vkva_vpp_core_test.cpp tests/capture/VkVaCaptureDriver.cpp)
    target_include_directories(vkva-vpp-core-test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tests/encode)
    target_link_libraries(vkva-vpp-core-test PRIVATE vkvideo-vaapi-core vkvideo-vaapi-encode)
    target_compile_options(vkva-vpp-core-test PRIVATE ${VKVA_WARNINGS})
    add_test(NAME VaapiVideoProcCore COMMAND vkva-vpp-core-test)
    set_tests_properties(VaapiVideoProcCore PROPERTIES LABELS "device-free")

    add_executable(vkva-trace-dump tests/trace/vkva_trace_dump.cpp)
    target_include_directories(vkva-trace-dump PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src/core ${VKVA_VA_INCLUDE_DIR} ${VULKAN_HEADERS_INCLUDE_DIR})
    target_link_libraries(vkva-trace-dump PRIVATE vkvideo-vaapi-trace)
    target_compile_options(vkva-trace-dump PRIVATE ${VKVA_WARNINGS})

    # The capture driver beside the device driver, and the device-free readers of captures.
    install(TARGETS vulkan_capture_drv_video LIBRARY DESTINATION ${VKVA_DRIVER_INSTALL_DIR} COMPONENT tools)
    install(TARGETS vkva-trace-dump vkva-references-replay vkva-packet-trace vkva-encode-replay vkva-decode-lists
            RUNTIME DESTINATION ${VKVA_TOOLS_INSTALL_DIR} COMPONENT tools)
endif()
