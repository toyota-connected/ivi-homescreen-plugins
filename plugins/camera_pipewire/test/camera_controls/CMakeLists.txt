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

add_executable(camera_pipewire_camera_controls_test
        camera_controls_test.cc
        ../../camera_controls.cc
        ../../../common/camera/device_controls.cc
)
target_include_directories(camera_pipewire_camera_controls_test PRIVATE
        ../..
        ../../../common)
target_link_libraries(camera_pipewire_camera_controls_test PRIVATE
        toolchain::toolchain
        gtest_main
        PkgConfig::PIPEWIRE
)
add_sanitizers(camera_pipewire_camera_controls_test)
add_test(NAME camera_pipewire_camera_controls_test
        COMMAND camera_pipewire_camera_controls_test)
