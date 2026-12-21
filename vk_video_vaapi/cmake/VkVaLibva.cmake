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

# The libva headers the VA-API driver builds against. It builds against them and never links libva:
# libva loads the driver. VAAPI_INCLUDE_DIR names the directory that holds va/va.h; empty, it comes
# from pkg-config's libva, or the compiler's default include path.
#
# Sets VKVA_LIBVA_USABLE, VKVA_VA_INCLUDE_DIR, VKVA_VA_MAJOR and VKVA_VA_MINOR, and VKVA_LIBVA_FOUND
# with pkg-config's libva variables. Without usable headers a normal build skips the driver with a
# warning and builds the rest; a driver-only build (VKVA_DRIVER_ONLY) has nothing else to build and
# stops. The top-level CMakeLists.txt includes this first in a driver-only build, so that the libva
# check comes before any other dependency's.
include_guard(GLOBAL)

set(VAAPI_INCLUDE_DIR "" CACHE PATH "Directory holding va/va.h; empty: pkg-config libva")
find_package(PkgConfig QUIET)
if(PKG_CONFIG_FOUND)
    pkg_check_modules(VKVA_LIBVA QUIET libva)
endif()
if(NOT VAAPI_INCLUDE_DIR)
    find_path(VKVA_VA_INCLUDE_DIR va/va.h HINTS ${VKVA_LIBVA_INCLUDE_DIRS})
else()
    find_path(VKVA_VA_INCLUDE_DIR va/va.h PATHS ${VAAPI_INCLUDE_DIR} NO_DEFAULT_PATH)
endif()
if(VKVA_DRIVER_ONLY)
    set(VKVA_SKIP_LEVEL FATAL_ERROR)
    set(VKVA_SKIP_NOTE "")
else()
    set(VKVA_SKIP_LEVEL WARNING)
    set(VKVA_SKIP_NOTE " Not building it.")
endif()
set(VKVA_LIBVA_USABLE OFF)
if(NOT VKVA_VA_INCLUDE_DIR)
    message(${VKVA_SKIP_LEVEL} "VA-API driver: va/va.h not found; set VAAPI_INCLUDE_DIR or install the libva headers.${VKVA_SKIP_NOTE}")
    return()
endif()
# VA-API 1.17 (libva 2.17) is the oldest the driver builds with: it names the AV1 encode fields and the encode
# attributes the driver reports.
file(STRINGS "${VKVA_VA_INCLUDE_DIR}/va/va_version.h" VKVA_VA_VERSION_LINES REGEX "^#define VA_M(AJOR|INOR)_VERSION +[0-9]+")
string(REGEX REPLACE ".*VA_MAJOR_VERSION +([0-9]+).*" "\\1" VKVA_VA_MAJOR "${VKVA_VA_VERSION_LINES}")
string(REGEX REPLACE ".*VA_MINOR_VERSION +([0-9]+).*" "\\1" VKVA_VA_MINOR "${VKVA_VA_VERSION_LINES}")
if(NOT VKVA_VA_MAJOR MATCHES "^[0-9]+$" OR NOT VKVA_VA_MINOR MATCHES "^[0-9]+$" OR
   "${VKVA_VA_MAJOR}.${VKVA_VA_MINOR}" VERSION_LESS 1.17)
    message(${VKVA_SKIP_LEVEL} "VA-API driver: the libva headers in ${VKVA_VA_INCLUDE_DIR} are VA-API ${VKVA_VA_MAJOR}.${VKVA_VA_MINOR}; "
                    "it needs 1.17 (libva 2.17) or newer.${VKVA_SKIP_NOTE}")
    return()
endif()
set(VKVA_LIBVA_USABLE ON)
message(STATUS "VA-API driver: libva headers in ${VKVA_VA_INCLUDE_DIR}, VA-API ${VKVA_VA_MAJOR}.${VKVA_VA_MINOR}")
