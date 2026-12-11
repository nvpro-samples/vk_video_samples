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

cmake_minimum_required(VERSION 3.20)

project(vk_ycbcr_mip_test LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The level-generation test dispatches a compute shader compiled at build time with the glslc
# find_package(Vulkan) reports, else one on PATH or in $VULKAN_SDK/bin. The lookup uses a cache
# variable of this test's own: it sets nothing another test reads.
if(Vulkan_GLSLC_EXECUTABLE)
    set(VK_YCBCR_MIP_TEST_GLSLC ${Vulkan_GLSLC_EXECUTABLE})
else()
    find_program(VK_YCBCR_MIP_TEST_GLSLC glslc HINTS "$ENV{VULKAN_SDK}/bin")
endif()
if(NOT VK_YCBCR_MIP_TEST_GLSLC)
    message(STATUS "vk_ycbcr_mip_test: glslc not found, skipping")
    return()
endif()

set(SHADER_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/shaders/downsample.comp)
set(SHADER_OUTPUTS)
foreach(IMAGE_FORMAT r8ui rg8ui r16ui rg16ui)
    set(SHADER_OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/downsample_${IMAGE_FORMAT}.inc)
    add_custom_command(
        OUTPUT ${SHADER_OUTPUT}
        COMMAND ${VK_YCBCR_MIP_TEST_GLSLC} -fshader-stage=compute --target-env=vulkan1.1
                -DIMAGE_FORMAT=${IMAGE_FORMAT} -mfmt=num -o ${SHADER_OUTPUT} ${SHADER_SOURCE}
        DEPENDS ${SHADER_SOURCE}
        COMMENT "Compiling downsample.comp for ${IMAGE_FORMAT}")
    list(APPEND SHADER_OUTPUTS ${SHADER_OUTPUT})
endforeach()

# The edge test: the same reduction through the texture unit, and conventional mip generation with
# its Y'CbCr mode.
foreach(IMAGE_FORMAT r8 rg8 r16 rg16)
    set(SHADER_OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/downsample_sampled_${IMAGE_FORMAT}.inc)
    add_custom_command(
        OUTPUT ${SHADER_OUTPUT}
        COMMAND ${VK_YCBCR_MIP_TEST_GLSLC} -fshader-stage=compute --target-env=vulkan1.1
                -DIMAGE_FORMAT=${IMAGE_FORMAT} -mfmt=num -o ${SHADER_OUTPUT}
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/downsample_sampled.comp
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/downsample_sampled.comp
        COMMENT "Compiling downsample_sampled.comp for ${IMAGE_FORMAT}")
    list(APPEND SHADER_OUTPUTS ${SHADER_OUTPUT})
endforeach()
foreach(IMAGE_FORMAT r8ui rg8ui r16ui rg16ui)
    set(SHADER_OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/mipgen_${IMAGE_FORMAT}.inc)
    add_custom_command(
        OUTPUT ${SHADER_OUTPUT}
        COMMAND ${VK_YCBCR_MIP_TEST_GLSLC} -fshader-stage=compute --target-env=vulkan1.1
                -DIMAGE_FORMAT=${IMAGE_FORMAT} -mfmt=num -o ${SHADER_OUTPUT}
                ${CMAKE_CURRENT_SOURCE_DIR}/shaders/mipgen.comp
        DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/shaders/mipgen.comp
        COMMENT "Compiling mipgen.comp for ${IMAGE_FORMAT}")
    list(APPEND SHADER_OUTPUTS ${SHADER_OUTPUT})
endforeach()

add_executable(${PROJECT_NAME} src/main.cpp ${SHADER_OUTPUTS})

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}                   # compiled shaders
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../include  # vulkan_ycbcr_image_mipmaps_nv.h
    ${VULKAN_HEADERS_INCLUDE_DIR}
    ${Vulkan_INCLUDE_DIR}
)

# Vulkan is loaded at run time (dlopen of the loader), so only the headers are needed.
target_compile_definitions(${PROJECT_NAME} PRIVATE VK_NO_PROTOTYPES VK_ENABLE_BETA_EXTENSIONS)
if(UNIX AND NOT APPLE)
    target_link_libraries(${PROJECT_NAME} PRIVATE dl)
endif()

install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION bin)

# A gpu test (the label contract of the top-level CMakeLists.txt): it exits 77 without a device
# that supports VK_NV_ycbcr_image_mipmaps, which CTest reports as skipped.
add_test(NAME YcbcrImageMipmapsTests COMMAND ${PROJECT_NAME})
set_tests_properties(YcbcrImageMipmapsTests PROPERTIES
                     LABELS "gpu"
                     SKIP_RETURN_CODE 77
                     TIMEOUT 1800)
