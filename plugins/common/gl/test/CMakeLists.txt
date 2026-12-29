# Copyright 2026 Toyota Connected North America
# SPDX-License-Identifier: Apache-2.0

# Named common_*_test, so the common workflow's CI runs it.
add_executable(common_gl_context_test gl_context_test.cc)
target_link_libraries(common_gl_context_test PRIVATE plugin_common_gl gtest_main)
add_sanitizers(common_gl_context_test)
add_test(NAME common_gl_context_test COMMAND common_gl_context_test)
