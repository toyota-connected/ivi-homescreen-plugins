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


add_executable(camera_picture_test
        picture_test.cc
        ../../picture.cc
        ../../flash_led.cc
        ../../device_orientation.cc
        ../../exposure_settler.cc
)
target_include_directories(camera_picture_test PRIVATE ../.. ${JPEG_INCLUDE_DIRS})
target_link_libraries(camera_picture_test PRIVATE
        toolchain::toolchain
        gtest_main
        PkgConfig::GIO
        ${JPEG_LIBRARIES}
)
ihs_target_add_logging(camera_picture_test)
add_sanitizers(camera_picture_test)
add_test(NAME camera_picture_test COMMAND camera_picture_test)
