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

// Against ALSA's own null device, which needs no sound card: it always has
// silence to give.

#include "alsa_sound.h"

#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <mutex>
#include <vector>

#include <gtest/gtest.h>

namespace camera_plugin {
namespace {

int64_t Now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

TEST(AlsaSound, GivesSoundUntilItIsStopped) {
  setenv("CAMERA_SOUND_SOURCE", "null", 1);
  std::mutex mutex;
  std::condition_variable changed;
  int64_t frames = 0;
  int64_t first = 0;
  bool silent = true;
  const int64_t before = Now();
  AlsaSound sound;
  ASSERT_TRUE(sound.Start(
      [&](const int16_t* samples, const int64_t count, const int64_t time) {
        const std::lock_guard lock(mutex);
        first = frames == 0 ? time : first;
        frames += count;
        for (int64_t i = 0; i < count * SoundSource::kChannels; ++i) {
          silent = silent && samples[i] == 0;
        }
        changed.notify_all();
      }));
  {
    std::unique_lock lock(mutex);
    EXPECT_TRUE(changed.wait_for(lock, std::chrono::seconds(10),
                                 [&] { return frames >= 4800; }));
  }
  sound.Stop();
  // Nothing comes after this, so there is no need for the lock.
  EXPECT_TRUE(silent);
  // Not from longer ago than the device holds.
  EXPECT_GT(first, before - 1'000'000'000);
  EXPECT_LE(first, Now());
  const int64_t then = frames;
  sound.Stop();
  EXPECT_EQ(frames, then);
}

TEST(AlsaSound, SaysThereIsNone) {
  setenv("CAMERA_SOUND_SOURCE", "no-such-device", 1);
  AlsaSound sound;
  EXPECT_FALSE(sound.Start([](const int16_t*, int64_t, int64_t) {}));
  sound.Stop();
}

}  // namespace
}  // namespace camera_plugin
