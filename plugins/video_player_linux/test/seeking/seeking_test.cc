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

// SourceSeekable(): what the player asks before it seeks or changes speed.

#include "seeking.h"

#include <gtest/gtest.h>

namespace video_player_linux {
namespace {

// |description| as a pipeline, set to |state|.  Waits for it to get there
// for up to |wait|; a live pipeline with nothing arriving never does.
GstElement* Started(const char* description,
                    const GstState state,
                    const GstClockTime wait) {
  GstElement* pipeline = gst_parse_launch(description, nullptr);
  if (pipeline == nullptr) {
    return nullptr;
  }
  gst_element_set_state(pipeline, state);
  gst_element_get_state(pipeline, nullptr, nullptr, wait);
  return pipeline;
}

void Release(GstElement* pipeline) {
  gst_element_set_state(pipeline, GST_STATE_NULL);
  gst_object_unref(pipeline);
}

TEST(Seeking, AFileCanSeek) {
  GstElement* pipeline = Started("filesrc location=" VIDEO_PLAYER_TEST_MEDIA_DIR
                                 "/h264_720p_bt709.mp4 ! qtdemux ! fakesink",
                                 GST_STATE_PAUSED, 5 * GST_SECOND);
  ASSERT_NE(pipeline, nullptr);
  EXPECT_EQ(SourceSeekable(pipeline), Seekable::kYes);
  Release(pipeline);
}

TEST(Seeking, ALiveSourceCannot) {
  // As an RTSP camera answers: live, with no other place to play from.
  GstElement* pipeline = Started(
      "appsrc is-live=true stream-type=stream format=time ! "
      "fakesink sync=false",
      GST_STATE_PLAYING, 0);
  ASSERT_NE(pipeline, nullptr);
  EXPECT_EQ(SourceSeekable(pipeline), Seekable::kNo);
  Release(pipeline);
}

TEST(Seeking, APipelineWithNothingInItDoesNotSay) {
  GstElement* pipeline = gst_pipeline_new(nullptr);
  ASSERT_NE(pipeline, nullptr);
  EXPECT_EQ(SourceSeekable(pipeline), Seekable::kUnknown);
  Release(pipeline);
}

}  // namespace
}  // namespace video_player_linux

int main(int argc, char** argv) {
  gst_init(&argc, &argv);
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
