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
project(vk_display_queue_test LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Threads REQUIRED)

# VulkanVideoDisplayQueue is a header-only template; the test uses the Vulkan headers only for its types, so it
# needs no device and no library.
add_executable(${PROJECT_NAME} src/main.cpp)

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/../..
    ${CMAKE_CURRENT_LIST_DIR}/../../../include
)
target_link_libraries(${PROJECT_NAME} PRIVATE Threads::Threads)

install(TARGETS ${PROJECT_NAME} RUNTIME DESTINATION bin)

# WHAT THIS GATES. The queue between the encoder and its input display: with the window closing at random
# points, every producer and consumer call returns, frames keep their order, nothing comes out after the end,
# and every frame is either shown or counted as dropped. A run that does not end fails the test.
#
# 0 means every run passed, 1 means a run failed or did not end.
enable_testing()
# Windows rounds short sleeps and timed waits up to its timer period (about 15 ms), so a run takes far
# longer there: fewer runs keep the test inside its timeout.
if(WIN32)
    set(DISPLAY_QUEUE_STRESS_RUNS 100)
else()
    set(DISPLAY_QUEUE_STRESS_RUNS 2000)
endif()
add_test(NAME DisplayQueueCloseStress
         COMMAND ${PROJECT_NAME} ${DISPLAY_QUEUE_STRESS_RUNS})
# LABELS: this is the CI gating set. See the top-level CMakeLists.txt note.
set_tests_properties(DisplayQueueCloseStress PROPERTIES
                     LABELS "device-free"
                     TIMEOUT 300)

message(STATUS "vk_display_queue_test: Configured")
