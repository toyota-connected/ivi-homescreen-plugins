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

add_executable(camera_pipewire_vk_preview_test
        vk_preview_test.cc
        ../../camera_modes.cc
        ../../nv12.cc
        ../../picture_rgb.cc
        ../../vk_preview.cc
)
# The include path only: linking platform_homescreen takes the whole shell.
target_include_directories(camera_pipewire_vk_preview_test PRIVATE
        ../..
        ${CMAKE_SOURCE_DIR}/third_party/Vulkan-Headers/include
        ${CMAKE_SOURCE_DIR}/shared/include
        ${CMAKE_BINARY_DIR}/shared/include
        $<TARGET_PROPERTY:platform_homescreen,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(camera_pipewire_vk_preview_test PRIVATE
        PkgConfig::PIPEWIRE
        plugin_common_vulkan
        toolchain::toolchain
        ${CMAKE_DL_LIBS}
        gtest_main
)
ihs_target_add_logging(camera_pipewire_vk_preview_test)
add_sanitizers(camera_pipewire_vk_preview_test)
add_test(NAME camera_pipewire_vk_preview_test
        COMMAND camera_pipewire_vk_preview_test)
