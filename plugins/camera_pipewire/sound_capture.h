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

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include <pipewire/pipewire.h>

namespace camera_plugin {

// Sound from a PipeWire source, as interleaved 16-bit samples.  On a connection
// and a thread of its own: converting a picture can hold the camera's thread up
// for longer than the sound's buffers last.  PipeWire's real-time thread only
// copies the sound into a queue, so none is lost when this one is late.
class SoundCapture {
 public:
  static constexpr int kRate = 48000;
  static constexpr int kChannels = 2;

  // |frames| captured from |time| on, in CLOCK_MONOTONIC's nanoseconds.  Called
  // on this object's thread.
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
  bool Start(const std::string& source, bool sink, OnSound on_sound);
  void Stop();

 private:
  // A piece of sound in the queue.
  struct Piece {
    static constexpr int64_t kFrames = 1024;
    int64_t time;
    int64_t frames;
    std::array<int16_t, static_cast<size_t>(kFrames* kChannels)> samples;
  };
  // Over half a second in the smallest usual buffers, of 128 frames.
  static constexpr size_t kPieces = 256;

  // On PipeWire's real-time thread.
  static void OnProcess(void* data);
  void Queue(const int16_t* samples, int64_t frames, int64_t time);
  // On this object's thread.
  static void OnQueued(void* data, uint64_t count);
  // With the loop locked.
  bool Connect(const std::string& source, bool sink);

  pw_thread_loop* loop_{};
  pw_context* context_{};
  pw_core* core_{};
  pw_stream* stream_{};
  spa_hook listener_{};
  spa_source* queued_{};
  OnSound on_sound_;
  // Written by OnProcess() up to |written_|, read by OnQueued() up to |read_|.
  std::vector<Piece> pieces_;
  std::atomic<size_t> written_{0};
  std::atomic<size_t> read_{0};
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_SOUND_CAPTURE_H
