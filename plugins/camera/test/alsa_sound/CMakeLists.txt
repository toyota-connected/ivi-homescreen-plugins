# Copyright 2026 Toyota Connected North America
# SPDX-License-Identifier: Apache-2.0

add_executable(camera_alsa_sound_test
        alsa_sound_test.cc
        ../../alsa_sound.cc
)
target_include_directories(camera_alsa_sound_test PRIVATE ../..)
target_link_libraries(camera_alsa_sound_test PRIVATE
        PkgConfig::CAMERA_ALSA
        plugin_common_camera_recorder
        gtest_main
        toolchain::toolchain
)
ihs_target_add_logging(camera_alsa_sound_test)
add_sanitizers(camera_alsa_sound_test)
add_test(NAME camera_alsa_sound_test COMMAND camera_alsa_sound_test)
