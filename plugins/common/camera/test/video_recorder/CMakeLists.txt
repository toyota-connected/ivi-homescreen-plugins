#
# Copyright 2026 Toyota Connected North America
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

pkg_check_modules(CAMERA_GST_PBUTILS IMPORTED_TARGET gstreamer-pbutils-1.0)
if (NOT CAMERA_GST_FOUND OR NOT CAMERA_GST_PBUTILS_FOUND)
    return ()
endif ()

add_executable(common_camera_video_recorder_test
        video_recorder_test.cc
        ../../recording_timeline.cc
        ../../mp4_turn.cc
        ../../video_recorder.cc
)
target_compile_definitions(common_camera_video_recorder_test PRIVATE
        CAMERA_GSTREAMER)
# The include path only: linking platform_homescreen takes the whole shell.
target_include_directories(common_camera_video_recorder_test PRIVATE
        ../..
        $<TARGET_PROPERTY:platform_homescreen,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(common_camera_video_recorder_test PRIVATE
        PkgConfig::CAMERA_GST
        PkgConfig::CAMERA_GST_PBUTILS
        toolchain::toolchain
        gtest_main
)
ihs_target_add_logging(common_camera_video_recorder_test)
add_sanitizers(common_camera_video_recorder_test)
add_test(NAME common_camera_video_recorder_test
        COMMAND common_camera_video_recorder_test)
