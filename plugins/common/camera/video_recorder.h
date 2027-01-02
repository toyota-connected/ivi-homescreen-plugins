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

#ifndef PLUGINS_COMMON_CAMERA_VIDEO_RECORDER_H
#define PLUGINS_COMMON_CAMERA_VIDEO_RECORDER_H

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace camera_plugin {

// Encodes pictures and sound to an MP4 file, with H.264 and AAC, by GStreamer.
// It does not know where they come from.  Safe to use from any thread.
class VideoRecorder {
 public:
  struct Settings {
    std::string path;
    int width{};
    int height{};
    double fps{30};
    // The counterclockwise turn players are to show it with: 0, 90, 180, 270.
    int rotation{};
    // In bits a second.  0: chosen here.
    int64_t video_bitrate{};
    int64_t sound_bitrate{};
    bool sound{};
    int sound_rate{48000};
    int sound_channels{2};
    // GStreamer's names of the H.264 encoders to try, in order.  Empty: those
    // known here, in hardware first.
    std::vector<std::string> encoders;
    // Called once, with the reason, if the recording stops by itself, as on a
    // full disk.  On a thread of GStreamer's.  Not after Finish() is back.
    std::function<void(const std::string& why)> on_stopped;
  };
  // Pictures in BT.601 video range, as the cameras give.
  struct I420Picture {
    const uint8_t* y;
    const uint8_t* u;
    const uint8_t* v;
    int y_stride;
    int u_stride;
    int v_stride;
  };

  // Whether this was built with GStreamer.
  static bool Available();

  explicit VideoRecorder(Settings settings);
  // Ends the recording as Finish() does.
  ~VideoRecorder();
  VideoRecorder(const VideoRecorder&) = delete;
  VideoRecorder& operator=(const VideoRecorder&) = delete;

  // Finds an encoder that works and gets ready, which takes a moment.  Gives
  // the reason if it cannot.
  std::optional<std::string> Begin();

  // Times are when it was captured, in nanoseconds of one steady clock.  The
  // recording starts with the first picture.  Pictures the encoder has no time
  // for are left out.
  void AddPicture(const I420Picture& picture, int64_t time);
  void AddSound(const int16_t* samples, int64_t frames, int64_t time);
  void Pause(int64_t now);
  void Resume(int64_t now);

  // Writes what is left and closes the file.  If the recording stopped by
  // itself, the file has what came before.  Gives the reason if there is no
  // video in it.
  std::optional<std::string> Finish();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace camera_plugin

#endif  // PLUGINS_COMMON_CAMERA_VIDEO_RECORDER_H
