#
# Copyright 2023-2024 Toyota Connected North America
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.
#

pkg_check_modules(CAMERA IMPORTED_TARGET REQUIRED libcamera)
pkg_check_modules(GIO IMPORTED_TARGET REQUIRED gio-2.0)
find_package(JPEG REQUIRED)

# libcamera's headers use std::span, from 0.6 on, so the code that includes
# them is C++20; Flutter's EncodableValue cannot be a map key under C++20, so
# the rest stays C++17 and sees no libcamera header.
add_library(plugin_camera_libcamera STATIC
        exposure_settler.cc
        libcamera_still.cc
)
set_target_properties(plugin_camera_libcamera PROPERTIES CXX_STANDARD 20)
target_link_libraries(plugin_camera_libcamera PRIVATE
        PkgConfig::CAMERA
        toolchain::toolchain
)
ihs_target_add_logging(plugin_camera_libcamera)

add_library(plugin_camera STATIC
        camera_plugin_c_api.cc
        camera_plugin.cc
        messages.cc
        camera_context.cc
        device_orientation.cc
        flash_led.cc
        picture.cc
)

target_include_directories(plugin_camera PUBLIC
        include
        ${JPEG_INCLUDE_DIRS}
)

target_link_libraries(plugin_camera PUBLIC
        plugin_camera_libcamera
        PkgConfig::GIO
        ${JPEG_LIBRARIES}
        flutter
        platform_homescreen
        plugin_common
        plugin_common_glib
)

if (BUILD_UNIT_TESTS)
    add_subdirectory(test/picture)
endif ()
