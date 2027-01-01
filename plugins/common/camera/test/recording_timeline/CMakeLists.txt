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

add_executable(common_camera_recording_timeline_test
        recording_timeline_test.cc
        ../../recording_timeline.cc
)
target_include_directories(common_camera_recording_timeline_test PRIVATE ../..)
target_link_libraries(common_camera_recording_timeline_test PRIVATE
        toolchain::toolchain
        gtest_main
)
add_sanitizers(common_camera_recording_timeline_test)
add_test(NAME common_camera_recording_timeline_test
        COMMAND common_camera_recording_timeline_test)
