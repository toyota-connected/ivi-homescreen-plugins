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

#ifndef PLUGINS_CAMERA_PIPEWIRE_SOUND_CAPTURE_H
#define PLUGINS_CAMERA_PIPEWIRE_SOUND_CAPTURE_H

#include <cstdint>
#include <functional>
#include <string>

#include <pipewire/pipewire.h>

namespace camera_plugin {

// Sound from a PipeWire source, as interleaved 16-bit samples.
class SoundCapture {
 public:
  static constexpr int kRate = 48000;
  static constexpr int kChannels = 2;

  // |frames| captured from |time| on, in CLOCK_MONOTONIC's nanoseconds.  Called
  // on PipeWire's thread.
  using OnSound =
      std::function<void(const int16_t* samples, int64_t frames, int64_t time)>;

  SoundCapture() = default;
  ~SoundCapture();
  SoundCapture(const SoundCapture&) = delete;
  SoundCapture& operator=(const SoundCapture&) = delete;

  // From the node named |source|, or with its serial number there: the default
  // source if it is empty.  With |sink| it is an output, and what it plays is
  // captured.  False if the stream cannot be made; that there is no sound
  // shows only by none coming.
  bool Start(pw_thread_loop* loop,
             pw_core* core,
             const std::string& source,
             bool sink,
             OnSound on_sound);
  void Stop();

 private:
  static void OnProcess(void* data);

  pw_thread_loop* loop_{};
  pw_stream* stream_{};
  spa_hook listener_{};
  OnSound on_sound_;
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_SOUND_CAPTURE_H
