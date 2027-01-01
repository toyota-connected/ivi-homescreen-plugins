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

#include <algorithm>

namespace camera_plugin {

namespace {

constexpr int64_t kSecond = 1'000'000'000;
// Less than is noticed, and more than the capture times jitter.
constexpr int64_t kSoundTolerance = 40'000'000;
// Sound this late is not waited for.
constexpr int64_t kSoundLate = kSecond;

int64_t ToFrames(const int64_t ns, const int rate) {
  return ns / 1000 * rate / 1'000'000;
}

int64_t ToTime(const int64_t frames, const int rate) {
  return frames / rate * kSecond + frames % rate * kSecond / rate;
}

}  // namespace

std::optional<int64_t> RecordingTimeline::At(const int64_t time) const {
  if (!start_ || paused_at_ || time < resumed_at_) {
    return std::nullopt;
  }
  return time - *start_ - paused_for_;
}

std::optional<int64_t> RecordingTimeline::Picture(const int64_t time) {
  if (!start_ && !paused_at_) {
    start_ = time;
    paused_for_ = 0;
  }
  const auto at = At(time);
  if (!at || *at <= last_picture_) {
    return std::nullopt;
  }
  last_picture_ = *at;
  return at;
}

std::optional<RecordingTimeline::Sound> RecordingTimeline::AddSound(
    const int64_t time,
    const int64_t frames,
    const int rate) {
  // Sound that began before the recording or a resume is cut, not left out.
  const int64_t from = start_ ? std::max(*start_, resumed_at_) : 0;
  const int64_t cut = ToFrames(std::max<int64_t>(from - time, 0), rate);
  if (cut >= frames) {
    return std::nullopt;
  }
  const auto at = At(std::max(time, from));
  if (!at) {
    return std::nullopt;
  }
  Sound sound{0, cut, ToTime(sound_frames_, rate)};
  const int64_t off = *at - sound.time;
  if (off > kSoundTolerance) {
    sound.silence = ToFrames(off, rate);
  } else if (off < -kSoundTolerance) {
    sound.skip += ToFrames(-off, rate);
    if (sound.skip >= frames) {
      return std::nullopt;
    }
  }
  sound_frames_ += sound.silence + frames - sound.skip;
  return sound;
}

std::optional<RecordingTimeline::Sound> RecordingTimeline::FillSound(
    const int rate) {
  const int64_t at = ToTime(sound_frames_, rate);
  const int64_t missing = last_picture_ - kSoundLate - at;
  if (missing <= 0) {
    return std::nullopt;
  }
  // Half a second more, so that this is not done for every picture.
  const Sound sound{ToFrames(missing + kSoundLate / 2, rate), 0, at};
  sound_frames_ += sound.silence;
  return sound;
}

void RecordingTimeline::Pause(const int64_t now) {
  if (!paused_at_) {
    paused_at_ = now;
  }
}

void RecordingTimeline::Resume(const int64_t now) {
  if (!paused_at_) {
    return;
  }
  if (start_) {
    paused_for_ += now - *paused_at_;
  }
  paused_at_.reset();
  resumed_at_ = now;
}

}  // namespace camera_plugin
