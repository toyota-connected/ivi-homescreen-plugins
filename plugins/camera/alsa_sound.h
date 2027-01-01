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

#ifndef PLUGINS_CAMERA_ALSA_SOUND_H_
#define PLUGINS_CAMERA_ALSA_SOUND_H_

#include <atomic>
#include <thread>

#include "camera/sound_source.h"

using snd_pcm_t = struct _snd_pcm;

namespace camera_plugin {

// ALSA's default device, or the one CAMERA_SOUND_SOURCE names, such as
// "plughw:CARD=Brio".  ALSA's default is PulseAudio or PipeWire where a system
// has those.
class AlsaSound final : public SoundSource {
 public:
  AlsaSound() = default;
  ~AlsaSound() override;
  AlsaSound(const AlsaSound&) = delete;
  AlsaSound& operator=(const AlsaSound&) = delete;

  bool Start(OnSound on_sound) override;
  void Stop() override;

 private:
  // On |thread_|.
  void Run() const;
  // Reads what has come.  False if the device is gone.
  bool Read() const;

  snd_pcm_t* pcm_{};
  OnSound on_sound_;
  std::atomic<bool> running_{false};
  std::thread thread_;
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_ALSA_SOUND_H_
