/*
 * Copyright 2026 Toyota Connected North America
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// SetSourceTimeout(): what each of playbin's sources gets, in its own unit.

#include "source_timeout.h"

#include <gtest/gtest.h>

namespace video_player_linux {
namespace {

TEST(SourceTimeout, AnHttpSourceTakesIt) {
  GstElement* source = gst_element_factory_make("souphttpsrc", nullptr);
  if (source == nullptr) {
    GTEST_SKIP() << "no souphttpsrc element";
  }
  SetSourceTimeout(source, 30);
  guint timeout = 0;
  g_object_get(source, "timeout", &timeout, nullptr);
  EXPECT_EQ(timeout, 30U);
  gst_object_unref(source);
}

TEST(SourceTimeout, AnRtspSourceTakesMicroseconds) {
  GstElement* source = gst_element_factory_make("rtspsrc", nullptr);
  if (source == nullptr) {
    GTEST_SKIP() << "no rtspsrc element";
  }
  SetSourceTimeout(source, 30);
  guint64 timeout = 0;
  g_object_get(source, "timeout", &timeout, nullptr);
  EXPECT_EQ(timeout, kRtspUdpTimeoutUs);
  gst_object_unref(source);
}

TEST(SourceTimeout, AFileHasNone) {
  GstElement* source = gst_element_factory_make("filesrc", nullptr);
  ASSERT_NE(source, nullptr);
  SetSourceTimeout(source, 30);  // and is left alone
  gst_object_unref(source);
}

}  // namespace
}  // namespace video_player_linux

int main(int argc, char** argv) {
  gst_init(&argc, &argv);
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
