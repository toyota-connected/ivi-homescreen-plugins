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

pkg_check_modules(EGL IMPORTED_TARGET egl)
pkg_check_modules(GLESV2 IMPORTED_TARGET glesv2)
if (NOT EGL_FOUND OR NOT GLESV2_FOUND)
    message(STATUS "camera_pipewire_preview_gl_test needs EGL and GLESv2")
    return()
endif ()

add_executable(camera_pipewire_preview_gl_test
        preview_gl_test.cc
        ../../preview_gl.cc
)
# The include path only: linking platform_homescreen takes the whole shell.
target_include_directories(camera_pipewire_preview_gl_test PRIVATE
        ../..
        $<TARGET_PROPERTY:platform_homescreen,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(camera_pipewire_preview_gl_test PRIVATE
        PkgConfig::EGL
        PkgConfig::GLESV2
        PkgConfig::PIPEWIRE
        toolchain::toolchain
        gtest_main
)
ihs_target_add_logging(camera_pipewire_preview_gl_test)
add_sanitizers(camera_pipewire_preview_gl_test)
add_test(NAME camera_pipewire_preview_gl_test
        COMMAND camera_pipewire_preview_gl_test)
