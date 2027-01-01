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

#ifndef PLUGINS_CAMERA_PIPEWIRE_RECORDING_TIMELINE_H
#define PLUGINS_CAMERA_PIPEWIRE_RECORDING_TIMELINE_H

#include <cstdint>
#include <optional>

namespace camera_plugin {

// Turns capture times, in nanoseconds of any steady clock, into times in the
// recording: from 0 at the first picture, with the pauses left out.
class RecordingTimeline {
 public:
  // The time of a picture captured at |time|, or nullopt if it is not to be
  // recorded: while paused, or captured before the last resume or picture.
  std::optional<int64_t> Picture(int64_t time);

  // What to do with sound: put |silence| frames before it, and leave out its
  // first |skip|.
  struct Sound {
    int64_t silence{};
    int64_t skip{};
    // The time of the first frame put in, silence or not.
    int64_t time{};
  };
  // For |frames| of sound captured from |time| on, at |rate|.  The sound stays
  // without gaps: small differences between the clocks are let be.  nullopt if
  // none of it is to be recorded, as before the first picture.
  std::optional<Sound> AddSound(int64_t time, int64_t frames, int rate);
  // The silence to put in where sound has stopped coming, as from a microphone
  // that was unplugged: nullopt while it keeps up with the pictures.
  std::optional<Sound> FillSound(int rate);

  void Pause(int64_t now);
  void Resume(int64_t now);

 private:
  [[nodiscard]] std::optional<int64_t> At(int64_t time) const;

  std::optional<int64_t> start_;
  std::optional<int64_t> paused_at_;
  // Captured before this: from before the last resume.
  int64_t resumed_at_{};
  int64_t paused_for_{};
  int64_t last_picture_{-1};
  // The frames of sound put in so far.
  int64_t sound_frames_{};
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_RECORDING_TIMELINE_H
