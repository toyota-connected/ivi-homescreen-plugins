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

#include <array>
#include <utility>

#include <spa/param/audio/format-utils.h>
#include <spa/pod/builder.h>

#include "plugins/common/common.h"

namespace camera_plugin {

SoundCapture::~SoundCapture() {
  Stop();
}

bool SoundCapture::Start(pw_thread_loop* loop,
                         pw_core* core,
                         const std::string& source,
                         const bool sink,
                         OnSound on_sound) {
  Stop();
  loop_ = loop;
  on_sound_ = std::move(on_sound);

  pw_thread_loop_lock(loop_);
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
  stream_ = pw_stream_new(core, "Camera sound", props);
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
    // Not with RT_PROCESS: the callback allocates.
    if (const int res = pw_stream_connect(
            stream_, PW_DIRECTION_INPUT, PW_ID_ANY,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                         PW_STREAM_FLAG_MAP_BUFFERS),
            params, 1);
        res < 0) {
      ihs::log::error("[SoundCapture] pw_stream_connect() error: {}", res);
      spa_hook_remove(&listener_);
      pw_stream_destroy(stream_);
      stream_ = nullptr;
    }
  }
  pw_thread_loop_unlock(loop_);
  return stream_ != nullptr;
}

void SoundCapture::Stop() {
  if (!stream_) {
    return;
  }
  pw_thread_loop_lock(loop_);
  spa_hook_remove(&listener_);
  pw_stream_destroy(stream_);
  stream_ = nullptr;
  pw_thread_loop_unlock(loop_);
}

// static
void SoundCapture::OnProcess(void* data) {
  const auto* self = static_cast<SoundCapture*>(data);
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
      self->on_sound_(
          reinterpret_cast<const int16_t*>(static_cast<const uint8_t*>(d.data) +
                                           d.chunk->offset),
          frames,
          time - delay -
              frames * static_cast<int64_t>(SPA_NSEC_PER_SEC) / kRate);
    }
    pw_stream_queue_buffer(self->stream_, buffer);
  }
}

}  // namespace camera_plugin
