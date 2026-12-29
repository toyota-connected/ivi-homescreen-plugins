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


add_executable(video_player_linux_vulkan_test
        vk_frame_ring_test.cc
        group_size_test.cc
        ../../dmabuf_import.cc
        ../../vk_frame_ring.cc
)
# The include path only: linking platform_homescreen takes the whole shell.
target_include_directories(video_player_linux_vulkan_test PRIVATE
        ../..
        ${CMAKE_SOURCE_DIR}/third_party/Vulkan-Headers/include
        ${CMAKE_SOURCE_DIR}/shared/include
        ${CMAKE_BINARY_DIR}/shared/include
        $<TARGET_PROPERTY:platform_homescreen,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(video_player_linux_vulkan_test PRIVATE
        PkgConfig::GST
        plugin_common_vulkan
        PkgConfig::GLES
        toolchain::toolchain
        ${CMAKE_DL_LIBS}
        gtest_main
)
ihs_target_add_logging(video_player_linux_vulkan_test)
add_sanitizers(video_player_linux_vulkan_test)
add_test(NAME video_player_linux_vulkan_test
        COMMAND video_player_linux_vulkan_test)
