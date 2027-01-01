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

#include "recording_timeline.h"

#include <gtest/gtest.h>

namespace {

using camera_plugin::RecordingTimeline;

constexpr int64_t kMs = 1'000'000;
constexpr int kRate = 48000;
// Any: the clock does not start at 0.
constexpr int64_t kStart = 5'000'000 * kMs;
// 20 ms of sound.
constexpr int64_t kFrames = 960;

TEST(RecordingTimeline, StartsWithTheFirstPicture) {
  RecordingTimeline timeline;
  EXPECT_FALSE(timeline.AddSound(kStart - 100 * kMs, kFrames, kRate));
  EXPECT_EQ(timeline.Picture(kStart), 0);
  EXPECT_EQ(timeline.Picture(kStart + 33 * kMs), 33 * kMs);
  // No time twice, which would not be a valid file.
  EXPECT_FALSE(timeline.Picture(kStart + 33 * kMs));
}

TEST(RecordingTimeline, CutsSoundFromBeforeTheFirstPicture) {
  RecordingTimeline timeline;
  ASSERT_TRUE(timeline.Picture(kStart));
  const auto sound = timeline.AddSound(kStart - 15 * kMs, kFrames, kRate);
  ASSERT_TRUE(sound);
  EXPECT_EQ(sound->time, 0);
  EXPECT_EQ(sound->silence, 0);
  EXPECT_EQ(sound->skip, 720);
}

TEST(RecordingTimeline, KeepsSoundWithoutGapsWhenItJitters) {
  RecordingTimeline timeline;
  ASSERT_TRUE(timeline.Picture(kStart));
  for (int i = 0; i < 100; ++i) {
    const int64_t jitter = (i % 3 - 1) * 10 * kMs;
    const auto sound =
        timeline.AddSound(kStart + i * 20 * kMs + jitter, kFrames, kRate);
    ASSERT_TRUE(sound) << i;
    EXPECT_EQ(sound->silence, 0) << i;
    if (i > 0) {
      EXPECT_EQ(sound->skip, 0) << i;
    }
  }
}

TEST(RecordingTimeline, FillsAGapWithSilence) {
  RecordingTimeline timeline;
  ASSERT_TRUE(timeline.Picture(kStart));
  ASSERT_TRUE(timeline.AddSound(kStart, kFrames, kRate));
  const auto sound = timeline.AddSound(kStart + 520 * kMs, kFrames, kRate);
  ASSERT_TRUE(sound);
  EXPECT_EQ(sound->time, 20 * kMs);
  EXPECT_EQ(sound->silence, kRate / 2);
  EXPECT_EQ(sound->skip, 0);
}

TEST(RecordingTimeline, FillsInForSoundThatStopped) {
  RecordingTimeline timeline;
  ASSERT_TRUE(timeline.Picture(kStart));
  ASSERT_TRUE(timeline.AddSound(kStart, kFrames, kRate));
  ASSERT_TRUE(timeline.Picture(kStart + 900 * kMs));
  EXPECT_FALSE(timeline.FillSound(kRate));
  ASSERT_TRUE(timeline.Picture(kStart + 1120 * kMs));
  const auto fill = timeline.FillSound(kRate);
  ASSERT_TRUE(fill);
  EXPECT_EQ(fill->time, 20 * kMs);
  EXPECT_EQ(fill->silence, 600 * kRate / 1000);
  EXPECT_FALSE(timeline.FillSound(kRate));
  // Sound from a time that was filled in already is left out.
  EXPECT_FALSE(timeline.AddSound(kStart + 100 * kMs, kFrames, kRate));
}

TEST(RecordingTimeline, LeavesPausesOut) {
  RecordingTimeline timeline;
  ASSERT_TRUE(timeline.Picture(kStart));
  for (int i = 0; i < 50; ++i) {
    ASSERT_TRUE(timeline.AddSound(kStart + i * 20 * kMs, kFrames, kRate));
  }
  timeline.Pause(kStart + 1000 * kMs);
  // Again, which changes nothing.
  timeline.Pause(kStart + 2000 * kMs);
  EXPECT_FALSE(timeline.Picture(kStart + 2000 * kMs));
  EXPECT_FALSE(timeline.AddSound(kStart + 2000 * kMs, kFrames, kRate));
  timeline.Resume(kStart + 4000 * kMs);
  // Captured while it was paused.
  EXPECT_FALSE(timeline.Picture(kStart + 3990 * kMs));
  EXPECT_EQ(timeline.Picture(kStart + 4010 * kMs), 1010 * kMs);
  const auto sound = timeline.AddSound(kStart + 3990 * kMs, kFrames, kRate);
  ASSERT_TRUE(sound);
  EXPECT_EQ(sound->time, 1000 * kMs);
  EXPECT_EQ(sound->silence, 0);
  EXPECT_EQ(sound->skip, 480);
}

TEST(RecordingTimeline, CanBePausedBeforeTheFirstPicture) {
  RecordingTimeline timeline;
  timeline.Pause(kStart);
  EXPECT_FALSE(timeline.Picture(kStart + 10 * kMs));
  timeline.Resume(kStart + 1000 * kMs);
  EXPECT_EQ(timeline.Picture(kStart + 1010 * kMs), 0);
}

}  // namespace
