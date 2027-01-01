/*
 * Copyright 2020-2025 Toyota Connected North America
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

#ifndef PLUGINS_COMMON_CAMERA_SOUND_SOURCE_H
#define PLUGINS_COMMON_CAMERA_SOUND_SOURCE_H

#include <cstdint>
#include <functional>

namespace camera_plugin {

// Where a recording's sound comes from, as interleaved 16-bit samples.
class SoundSource {
 public:
  static constexpr int kRate = 48000;
  static constexpr int kChannels = 2;

  // |frames| captured from |time| on, in CLOCK_MONOTONIC's nanoseconds.  Called
  // on the source's thread.
  using OnSound =
      std::function<void(const int16_t* samples, int64_t frames, int64_t time)>;

  SoundSource() = default;
  // Stops it.
  virtual ~SoundSource() = default;
  SoundSource(const SoundSource&) = delete;
  SoundSource& operator=(const SoundSource&) = delete;

  // May take a moment.  False if there is none; that it gives no sound shows
  // only by none coming.
  virtual bool Start(OnSound on_sound) = 0;
  // |on_sound| is not called after this.
  virtual void Stop() = 0;
};

}  // namespace camera_plugin

#endif  // PLUGINS_COMMON_CAMERA_SOUND_SOURCE_H
