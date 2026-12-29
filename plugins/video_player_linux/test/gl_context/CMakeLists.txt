# Copyright 2026 Toyota Connected North America
# SPDX-License-Identifier: Apache-2.0

add_executable(video_player_linux_gl_context_test
        gl_context_test.cc
        ../../gl_context.cc
)
# The include path only: linking platform_homescreen takes the whole shell.
target_include_directories(video_player_linux_gl_context_test PRIVATE
        ../..
        $<TARGET_PROPERTY:platform_homescreen,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(video_player_linux_gl_context_test PRIVATE
        PkgConfig::GLES
        toolchain::toolchain
        gtest_main
)
ihs_target_add_logging(video_player_linux_gl_context_test)
add_sanitizers(video_player_linux_gl_context_test)
add_test(NAME video_player_linux_gl_context_test
        COMMAND video_player_linux_gl_context_test)
