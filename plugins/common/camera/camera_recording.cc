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

#include "camera_recording.h"

#include <chrono>
#include <filesystem>
#include <system_error>
#include <utility>

#include "logging/logging.h"

namespace camera_plugin {

namespace {

// How long a source may take to give its first sound.
constexpr std::chrono::milliseconds kSoundWait{1500};

// CLOCK_MONOTONIC, as the sources' times.
int64_t Now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

CameraRecording::CameraRecording(VideoRecorder::Settings settings,
                                 std::unique_ptr<SoundSource> sound)
    : settings_(std::move(settings)), sound_(std::move(sound)) {
  settings_.sound_rate = SoundSource::kRate;
  settings_.sound_channels = SoundSource::kChannels;
}

bool CameraRecording::StartSound() {
  if (!sound_ ||
      !sound_->Start([this](const int16_t* samples, const int64_t frames,
                            const int64_t time) {
        if (recording_) {
          recorder_->AddSound(samples, frames, time);
          return;
        }
        const std::lock_guard lock(sound_mutex_);
        sound_came_ = true;
        sound_changed_.notify_all();
      })) {
    return false;
  }
  std::unique_lock lock(sound_mutex_);
  if (!sound_changed_.wait_for(lock, kSoundWait,
                               [this] { return sound_came_; })) {
    lock.unlock();
    ihs::log::warn("[CameraRecording] no sound came");
    sound_->Stop();
    return false;
  }
  return true;
}

std::optional<std::string> CameraRecording::Begin() {
  if (settings_.sound && !StartSound()) {
    ihs::log::warn("[CameraRecording] recording without sound");
    settings_.sound = false;
  }
  recorder_ = std::make_unique<VideoRecorder>(settings_);
  auto why = recorder_->Begin();
  if (why) {
    if (sound_) {
      sound_->Stop();
    }
    std::error_code ignored;
    std::filesystem::remove(settings_.path, ignored);
    return why;
  }
  recording_ = true;
  return std::nullopt;
}

void CameraRecording::Pause() {
  recorder_->Pause(Now());
}

void CameraRecording::Resume() {
  recorder_->Resume(Now());
}

std::optional<std::string> CameraRecording::Finish() {
  if (sound_) {
    sound_->Stop();
  }
  if (!recording_.exchange(false)) {
    return std::nullopt;  // never began, or is finished
  }
  auto why = recorder_->Finish();
  if (why) {
    std::error_code ignored;
    std::filesystem::remove(settings_.path, ignored);
  }
  return why;
}

}  // namespace camera_plugin
