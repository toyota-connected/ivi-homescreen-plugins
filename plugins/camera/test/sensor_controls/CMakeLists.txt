# Copyright 2026 Toyota Connected North America
# SPDX-License-Identifier: Apache-2.0

add_executable(camera_sensor_controls_test
        sensor_controls_test.cc
        ../../sensor_controls.cc
)
set_target_properties(camera_sensor_controls_test PROPERTIES CXX_STANDARD 20)
target_include_directories(camera_sensor_controls_test PRIVATE
        ../..
        ../../../common
)
target_link_libraries(camera_sensor_controls_test PRIVATE
        PkgConfig::CAMERA
        gtest_main
        toolchain::toolchain
)
target_link_options(camera_sensor_controls_test PRIVATE ${CAMERA_LINK_OPTIONS})
add_sanitizers(camera_sensor_controls_test)
add_test(NAME camera_sensor_controls_test COMMAND camera_sensor_controls_test)
# For a libcamera outside the loader's folders, whose libcamera.so does not find
# its own libcamera-base.so.
set_tests_properties(camera_sensor_controls_test PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=${CAMERA_LIBDIR}")
