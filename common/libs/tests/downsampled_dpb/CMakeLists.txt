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

project(vk_downsampled_dpb_test LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# The storage-view checks dispatch compute shaders compiled at build time.
if(Vulkan_GLSLC_EXECUTABLE)
    set(GLSLC_EXECUTABLE ${Vulkan_GLSLC_EXECUTABLE})
else()
    find_program(GLSLC_EXECUTABLE glslc HINTS "$ENV{VULKAN_SDK}/bin")
endif()
if(NOT GLSLC_EXECUTABLE)
    message(STATUS "vk_downsampled_dpb_test: glslc not found, skipping")
    return()
endif()

set(SHADER_OUTPUTS)
foreach(SHADER readlayers probe)
    set(SHADER_SOURCE ${CMAKE_CURRENT_SOURCE_DIR}/shaders/${SHADER}.comp)
    foreach(VARIANT "r8ui;1" "rg8ui;2")
        list(GET VARIANT 0 IMAGE_FORMAT)
        list(GET VARIANT 1 COMPONENTS)
        set(SHADER_OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/${SHADER}_${IMAGE_FORMAT}.inc)
        add_custom_command(
            OUTPUT ${SHADER_OUTPUT}
            COMMAND ${GLSLC_EXECUTABLE} -fshader-stage=compute --target-env=vulkan1.1
                    -DIMAGE_FORMAT=${IMAGE_FORMAT} -DCOMPONENTS=${COMPONENTS} -mfmt=num -o ${SHADER_OUTPUT} ${SHADER_SOURCE}
            DEPENDS ${SHADER_SOURCE}
            COMMENT "Compiling ${SHADER}.comp for ${IMAGE_FORMAT}")
        list(APPEND SHADER_OUTPUTS ${SHADER_OUTPUT})
    endforeach()
endforeach()

add_executable(${PROJECT_NAME} src/main.cpp ${SHADER_OUTPUTS})

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_BINARY_DIR}                   # compiled shaders
    ${CMAKE_CURRENT_SOURCE_DIR}/../../../include  # vulkan_video_encode_downsampled_pictures_nv.h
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
# that supports VK_NV_video_encode_downsampled_pictures and an encode profile, which CTest reports
# as skipped.
add_test(NAME DownsampledDpbImageTests COMMAND ${PROJECT_NAME})
set_tests_properties(DownsampledDpbImageTests PROPERTIES
                     LABELS "gpu"
                     SKIP_RETURN_CODE 77
                     TIMEOUT 600)
