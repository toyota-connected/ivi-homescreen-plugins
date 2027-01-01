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

#include "sound_capture.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <utility>

#include <spa/param/audio/format-utils.h>
#include <spa/pod/builder.h>

#include "plugins/common/common.h"

namespace camera_plugin {

SoundCapture::~SoundCapture() {
  Stop();
}

bool SoundCapture::Start(const std::string& source,
                         const bool sink,
                         OnSound on_sound) {
  Stop();
  on_sound_ = std::move(on_sound);
  pieces_.resize(kPieces);
  written_ = 0;
  read_ = 0;

  pw_init(nullptr, nullptr);
  loop_ = pw_thread_loop_new("camera-sound", nullptr);
  if (!loop_ || pw_thread_loop_start(loop_) != 0) {
    ihs::log::error("[SoundCapture] could not start a PipeWire thread");
    Stop();
    return false;
  }
  pw_thread_loop_lock(loop_);
  const bool connected = Connect(source, sink);
  pw_thread_loop_unlock(loop_);
  if (!connected) {
    Stop();
  }
  return connected;
}

bool SoundCapture::Connect(const std::string& source, const bool sink) {
  context_ = pw_context_new(pw_thread_loop_get_loop(loop_), nullptr, 0);
  core_ = context_ ? pw_context_connect(context_, nullptr, 0) : nullptr;
  if (!core_) {
    ihs::log::error("[SoundCapture] could not connect to PipeWire");
    return false;
  }
  queued_ = pw_loop_add_event(pw_thread_loop_get_loop(loop_), OnQueued, this);
  if (!queued_) {
    ihs::log::error("[SoundCapture] could not add an event to the thread");
    return false;
  }
  pw_properties* props =
      pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY,
                        "Capture", PW_KEY_MEDIA_ROLE, "Camera", nullptr);
  if (!source.empty()) {
    // That one or none.
    pw_properties_set(props, "target.object", source.c_str());
    pw_properties_set(props, "node.dont-fallback", "true");
  }
  if (sink) {
    pw_properties_set(props, "stream.capture.sink", "true");
  }
  stream_ = pw_stream_new(core_, "Camera sound", props);
  if (stream_) {
    static const pw_stream_events events = [] {
      pw_stream_events e{};
      e.version = PW_VERSION_STREAM_EVENTS;
      e.process = OnProcess;
      return e;
    }();
    pw_stream_add_listener(stream_, &listener_, &events, this);

    std::array<uint8_t, 1024> pod{};
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, pod.data(),
                         static_cast<uint32_t>(pod.size()));
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_S16;
    info.rate = kRate;
    info.channels = kChannels;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    const spa_pod* params[1] = {
        spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info)};
    if (const int res = pw_stream_connect(
            stream_, PW_DIRECTION_INPUT, PW_ID_ANY,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                         PW_STREAM_FLAG_MAP_BUFFERS |
                                         PW_STREAM_FLAG_RT_PROCESS),
            params, 1);
        res < 0) {
      ihs::log::error("[SoundCapture] pw_stream_connect() error: {}", res);
      spa_hook_remove(&listener_);
      pw_stream_destroy(stream_);
      stream_ = nullptr;
    }
  }
  return stream_ != nullptr;
}

void SoundCapture::Stop() {
  if (!loop_) {
    return;
  }
  // OnQueued() is not running after this, nor OnProcess() once disconnected.
  pw_thread_loop_stop(loop_);
  if (stream_) {
    pw_stream_disconnect(stream_);
    spa_hook_remove(&listener_);
    pw_stream_destroy(stream_);
    stream_ = nullptr;
  }
  if (queued_) {
    pw_loop_destroy_source(pw_thread_loop_get_loop(loop_), queued_);
    queued_ = nullptr;
  }
  if (core_) {
    pw_core_disconnect(core_);
    core_ = nullptr;
  }
  if (context_) {
    pw_context_destroy(context_);
    context_ = nullptr;
  }
  pw_thread_loop_destroy(loop_);
  loop_ = nullptr;
}

// static
void SoundCapture::OnProcess(void* data) {
  auto* self = static_cast<SoundCapture*>(data);
  pw_time now{};
  if (pw_stream_get_time_n(self->stream_, &now, sizeof(now)) < 0) {
    return;
  }
  // How long ago the sound was captured.
  const int64_t delay =
      now.rate.denom == 0 ? 0
                          : now.delay * static_cast<int64_t>(SPA_NSEC_PER_SEC) *
                                static_cast<int64_t>(now.rate.num) /
                                static_cast<int64_t>(now.rate.denom);
  while (pw_buffer* buffer = pw_stream_dequeue_buffer(self->stream_)) {
    const spa_data& d = buffer->buffer->datas[0];
    if (d.data != nullptr && d.chunk != nullptr && d.chunk->size > 0) {
      const auto frames = static_cast<int64_t>(
          d.chunk->size / (sizeof(int16_t) * static_cast<size_t>(kChannels)));
      int64_t time = now.now;
#if PW_CHECK_VERSION(1, 0, 5)
      // Of the cycle it came in, where this thread has fallen behind.
      if (buffer->time != 0) {
        time = static_cast<int64_t>(buffer->time);
      }
#endif
      self->Queue(reinterpret_cast<const int16_t*>(
                      static_cast<const uint8_t*>(d.data) + d.chunk->offset),
                  frames,
                  time - delay -
                      frames * static_cast<int64_t>(SPA_NSEC_PER_SEC) / kRate);
    }
    pw_stream_queue_buffer(self->stream_, buffer);
  }
  pw_loop_signal_event(pw_thread_loop_get_loop(self->loop_), self->queued_);
}

void SoundCapture::Queue(const int16_t* samples,
                         const int64_t frames,
                         const int64_t time) {
  size_t written = written_.load(std::memory_order_relaxed);
  for (int64_t at = 0; at < frames; at += Piece::kFrames) {
    if (written - read_.load(std::memory_order_acquire) == kPieces) {
      return;  // full: the times show what is missing
    }
    Piece& piece = pieces_[written % kPieces];
    piece.frames = std::min(frames - at, Piece::kFrames);
    piece.time = time + at * static_cast<int64_t>(SPA_NSEC_PER_SEC) / kRate;
    std::memcpy(
        piece.samples.data(), samples + at * kChannels,
        static_cast<size_t>(piece.frames * kChannels) * sizeof(int16_t));
    written_.store(++written, std::memory_order_release);
  }
}

// static
void SoundCapture::OnQueued(void* data, uint64_t /*count*/) {
  auto* self = static_cast<SoundCapture*>(data);
  size_t read = self->read_.load(std::memory_order_relaxed);
  while (read != self->written_.load(std::memory_order_acquire)) {
    const Piece& piece = self->pieces_[read % kPieces];
    self->on_sound_(piece.samples.data(), piece.frames, piece.time);
    self->read_.store(++read, std::memory_order_release);
  }
}

}  // namespace camera_plugin
