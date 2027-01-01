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

add_executable(common_device_controls_test
        device_controls_test.cc
        ../../device_controls.cc
)
target_include_directories(common_device_controls_test PRIVATE ../../..)
target_link_libraries(common_device_controls_test PRIVATE
        toolchain::toolchain
        gtest_main
)
add_sanitizers(common_device_controls_test)
add_test(NAME common_device_controls_test
        COMMAND common_device_controls_test)
