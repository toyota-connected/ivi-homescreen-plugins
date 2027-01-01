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

#ifndef PLUGINS_CAMERA_PIPEWIRE_CAMERA_RECORDING_H
#define PLUGINS_CAMERA_PIPEWIRE_CAMERA_RECORDING_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>

#include "sound_capture.h"
#include "video_recorder.h"

namespace camera_plugin {

// A recording under way: the pictures it is given, and sound from PipeWire.
class CameraRecording {
 public:
  explicit CameraRecording(VideoRecorder::Settings settings);

  // Starts the sound, if it is asked for, and the encoders.  Takes a moment,
  // so not on the platform thread.  Without sound if none comes.  Gives the
  // reason if it cannot record.
  std::optional<std::string> Begin();

  // Called on PipeWire's thread.
  void AddPicture(const VideoRecorder::I420Picture& picture, int64_t time) {
    recorder_->AddPicture(picture, time);
  }
  void Pause();
  void Resume();
  // Goes on in silence: for when the PipeWire connection is to go.
  void StopSound();
  // Stops the sound and writes the file, or deletes it and gives the reason if
  // there is no whole video in it.  Takes a moment.  Does nothing the second
  // time.
  std::optional<std::string> Finish();

  [[nodiscard]] const std::string& path() const { return settings_.path; }

 private:
  bool StartSound();

  VideoRecorder::Settings settings_;
  std::unique_ptr<VideoRecorder> recorder_;
  // Set on PipeWire's thread.
  std::mutex sound_mutex_;
  std::condition_variable sound_changed_;
  bool sound_came_{false};
  std::atomic<bool> recording_{false};
  // Last, so that it stops first.
  SoundCapture sound_;
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_CAMERA_RECORDING_H
