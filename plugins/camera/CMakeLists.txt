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

# Apart, as libcamera's headers need C++20.
add_library(plugin_camera_libcamera STATIC
        libcamera_list.cc
        libcamera_view.cc
        sensor_controls.cc
        v4l2_controls.cc
)
set_target_properties(plugin_camera_libcamera PROPERTIES CXX_STANDARD 20)
target_link_libraries(plugin_camera_libcamera PRIVATE
        PkgConfig::CAMERA
        flutter
        plugin_common_camera_view
        toolchain::toolchain
)
ihs_target_add_logging(plugin_camera_libcamera)

# A static build has a libc++ of its own, and libcamera, where Clang built it, a
# shared one.  The linker exports what both have, so that the shared one would
# use half of the other's, and crash.
if (ENABLE_STATIC_LINK AND STDLIB STREQUAL "libc++")
    set(CAMERA_LINK_OPTIONS "LINKER:--exclude-libs,libc++.a:libc++abi.a")
    target_link_options(plugin_camera_libcamera INTERFACE ${CAMERA_LINK_OPTIONS})
endif ()

add_library(plugin_camera STATIC
        camera_plugin_c_api.cc
        camera_plugin.cc
)

target_include_directories(plugin_camera PUBLIC
        include
)

target_link_libraries(plugin_camera PUBLIC
        plugin_camera_libcamera
        flutter
        platform_homescreen
        plugin_common
        plugin_common_camera_host
)

# The sound of videos: they have none without it.
pkg_check_modules(CAMERA_ALSA IMPORTED_TARGET alsa)
if (CAMERA_ALSA_FOUND)
    target_sources(plugin_camera PRIVATE alsa_sound.cc)
    target_compile_definitions(plugin_camera PRIVATE CAMERA_ALSA)
    target_link_libraries(plugin_camera PRIVATE PkgConfig::CAMERA_ALSA)
    if (BUILD_UNIT_TESTS)
        add_subdirectory(test/alsa_sound)
    endif ()
else ()
    message(STATUS "camera plugin: no ALSA, so videos have no sound")
endif ()

if (BUILD_UNIT_TESTS)
    add_subdirectory(test/sensor_controls)
endif ()
