# Copyright 2026 Toyota Connected North America
# SPDX-License-Identifier: Apache-2.0

if (NOT TARGET plugin_common_camera_view)
    return ()
endif ()

add_executable(common_camera_view_test camera_view_test.cc)
target_link_libraries(common_camera_view_test PRIVATE
        plugin_common_camera_view
        gtest_main
)
add_sanitizers(common_camera_view_test)
add_test(NAME common_camera_view_test COMMAND common_camera_view_test)
