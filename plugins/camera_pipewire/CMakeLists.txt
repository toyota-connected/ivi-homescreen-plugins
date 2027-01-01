#
# Copyright 2023-2025 Toyota Connected North America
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
find_package(PkgConfig REQUIRED)

pkg_check_modules(GLIB IMPORTED_TARGET REQUIRED glib-2.0)
pkg_check_modules(PIPEWIRE IMPORTED_TARGET REQUIRED libpipewire-0.3)
pkg_check_modules(JPEG IMPORTED_TARGET REQUIRED libjpeg)
pkg_check_modules(EGL IMPORTED_TARGET REQUIRED egl glesv2)
# Encodes and writes recorded videos.  Without it there is no recording.
pkg_check_modules(CAMERA_GST IMPORTED_TARGET
        gstreamer-1.0>=1.20 gstreamer-app-1.0 gstreamer-audio-1.0
        gstreamer-video-1.0)

add_library(plugin_camera_pipewire STATIC
        camera_plugin_c_api.cc
        camera_plugin.cc
        messages.g.cc
        camera_stream.cc
        camera_stream.h
        preview_gl.cc
        preview_gl.h
        camera_controls.cc
        camera_controls.h
        camera_modes.cc
        camera_modes.h
        picture_rgb.cc
        picture_rgb.h
        vk_preview.cc
        vk_preview.h
        camera_names.cc
        camera_names.h
        camera_placement.cc
        camera_placement.h
        camera_recording.cc
        camera_recording.h
        recording_timeline.cc
        recording_timeline.h
        sound_capture.cc
        sound_capture.h
        mp4_turn.cc
        mp4_turn.h
        video_recorder.cc
        video_recorder.h
        i420.cc
        i420.h
        nv12.cc
        nv12.h
        pipewire_graph.cc
        pipewire_graph.h
)

target_include_directories(plugin_camera_pipewire PUBLIC
        include
)
# The Vulkan preview (vk_preview.cc): ivi-homescreen's vendored Vulkan-Headers
# and the ihs ABI (ihs/platform_view.h, ihs_pv_vulkan_context) with its
# generated ihs_export.h.  No libvulkan link: entry points come from the
# shell's vkGetInstanceProcAddr.
target_include_directories(plugin_camera_pipewire PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/third_party/Vulkan-Headers/include
        ${CMAKE_SOURCE_DIR}/shared/include
        ${CMAKE_BINARY_DIR}/shared/include
)

target_link_libraries(plugin_camera_pipewire PUBLIC
        PkgConfig::GLIB
        PkgConfig::PIPEWIRE
        PkgConfig::JPEG
        PkgConfig::EGL
        flutter
        platform_homescreen
        plugin_common
        plugin_common_camera
        plugin_common_gl
        plugin_common_vulkan
        plugin_common_glib
)

if (CAMERA_GST_FOUND)
    target_compile_definitions(plugin_camera_pipewire PRIVATE
            CAMERA_PIPEWIRE_GSTREAMER)
    target_link_libraries(plugin_camera_pipewire PUBLIC PkgConfig::CAMERA_GST)
else ()
    message(STATUS "camera_pipewire: no GStreamer, so no video recording")
endif ()

if (BUILD_UNIT_TESTS)
    add_subdirectory(test/camera_controls)
    add_subdirectory(test/camera_modes)
    add_subdirectory(test/camera_names)
    add_subdirectory(test/camera_placement)
    add_subdirectory(test/find_cameras)
    add_subdirectory(test/i420)
    add_subdirectory(test/nv12)
    add_subdirectory(test/picture_rgb)
    add_subdirectory(test/preview_gl)
    add_subdirectory(test/recording_timeline)
    add_subdirectory(test/video_recorder)
    add_subdirectory(test/vk_preview)
endif ()
