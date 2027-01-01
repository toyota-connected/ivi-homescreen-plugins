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

#include "alsa_sound.h"

#include <alsa/asoundlib.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <utility>

#include "logging/logging.h"

namespace camera_plugin {

namespace {

// How much sound the device holds for a thread that is late.
constexpr unsigned int kBufferMicroseconds = 500'000;
// How long to wait for sound before looking whether to stop.
constexpr int kWaitMilliseconds = 100;
constexpr snd_pcm_sframes_t kPiece = 1024;
constexpr snd_pcm_sframes_t kBufferFrames =
    SoundSource::kRate / 1000 * (kBufferMicroseconds / 1000);

int64_t Now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

AlsaSound::~AlsaSound() {
  AlsaSound::Stop();
}

bool AlsaSound::Start(OnSound on_sound) {
  Stop();
  const char* wanted = std::getenv("CAMERA_SOUND_SOURCE");
  const char* name = wanted != nullptr && *wanted != '\0' ? wanted : "default";
  // Not to wait for a device that is in use.
  int res = snd_pcm_open(&pcm_, name, SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK);
  if (res < 0) {
    ihs::log::warn("[AlsaSound] cannot open {}: {}", name, snd_strerror(res));
    pcm_ = nullptr;
    return false;
  }
  res = snd_pcm_set_params(pcm_, SND_PCM_FORMAT_S16,
                           SND_PCM_ACCESS_RW_INTERLEAVED, kChannels, kRate, 1,
                           kBufferMicroseconds);
  if (res >= 0) {
    res = snd_pcm_start(pcm_);
  }
  if (res < 0) {
    ihs::log::warn("[AlsaSound] {} gives no {} Hz stereo: {}", name,
                   static_cast<int>(kRate), snd_strerror(res));
    Stop();
    return false;
  }
  ihs::log::debug("[AlsaSound] sound from {}", name);
  on_sound_ = std::move(on_sound);
  running_ = true;
  thread_ = std::thread([this] { Run(); });
  return true;
}

void AlsaSound::Stop() {
  running_ = false;
  if (thread_.joinable()) {
    thread_.join();
  }
  if (pcm_ != nullptr) {
    snd_pcm_close(pcm_);
    pcm_ = nullptr;
  }
}

void AlsaSound::Run() const {
  while (running_) {
    int res = snd_pcm_wait(pcm_, kWaitMilliseconds);
    if (res == 0) {
      continue;
    }
    if (res > 0 && Read()) {
      continue;
    }
    if (res > 0) {
      // Why it could not be read.
      res = static_cast<int>(snd_pcm_avail_update(pcm_));
    }
    // Late, or back from sleep: on with what comes now.  The recorder puts
    // silence where sound is missing.
    if (res >= 0 ||
        (snd_pcm_recover(pcm_, res, 1) >= 0 && snd_pcm_start(pcm_) >= 0)) {
      continue;
    }
    ihs::log::warn("[AlsaSound] the sound stopped: {}", snd_strerror(res));
    return;
  }
  // What came since the last wait, up to a quarter of the buffer.
  Read();
}

bool AlsaSound::Read() const {
  // Cleared, as a device such as "null" leaves it as it is.
  std::array<int16_t, static_cast<size_t>(kPiece * kChannels)> samples{};
  // No more than the device holds, which "null" has again at once.
  snd_pcm_sframes_t left = kBufferFrames;
  while (left > 0) {
    snd_pcm_sframes_t available = 0;
    snd_pcm_sframes_t delay = 0;
    if (snd_pcm_avail_delay(pcm_, &available, &delay) < 0) {
      return false;
    }
    if (available <= 0) {
      return true;
    }
    // |delay| is how long ago the next frame to be read was captured.
    const int64_t time =
        Now() - static_cast<int64_t>(delay) * 1'000'000'000 / kRate;
    const snd_pcm_sframes_t got = snd_pcm_readi(
        pcm_, samples.data(),
        static_cast<snd_pcm_uframes_t>(std::min(available, kPiece)));
    if (got == -EAGAIN) {
      return true;
    }
    if (got < 0) {
      return false;
    }
    on_sound_(samples.data(), got, time);
    left -= got;
  }
  return true;
}

}  // namespace camera_plugin
