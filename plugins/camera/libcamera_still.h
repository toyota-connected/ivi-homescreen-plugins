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

#ifndef PLUGINS_CAMERA_LIBCAMERA_STILL_H_
#define PLUGINS_CAMERA_LIBCAMERA_STILL_H_

// Still pictures from libcamera.  This header has no libcamera or Flutter
// headers in it: libcamera's need C++20, and Flutter's EncodableValue cannot
// be a map key under C++20, so only libcamera_still.cc is built as C++20.

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace camera_plugin {

// A camera libcamera lists.
struct StillCameraInfo {
  std::string id;
  // "front", "back" or "external".
  std::string lens_facing;
  // libcamera's Rotation: the counterclockwise turn that makes its pictures
  // upright on the device in its natural orientation.
  int32_t rotation{};
};

// A picture in NV12, its rows packed, whatever the camera gave.
struct StillFrame {
  uint32_t width{};
  uint32_t height{};
  std::vector<uint8_t> y;
  // Interleaved Cb and Cr at half the width and height.
  std::vector<uint8_t> uv;
  // Degrees counterclockwise the picture still needs to be upright on the
  // device in its natural orientation: the camera's mounting less what
  // libcamera turned already.
  int rotation{};
  // Y 0 to 255, as JPEG wants, rather than 16 to 235.
  bool full_range{};
  // The sensor's gain, in times its lowest, where libcamera gives it.
  std::optional<double> gain;
};

struct StillOptions {
  // 0 by 0: the camera's own still size, its largest.
  uint32_t width{1280};
  uint32_t height{720};
  // Frames to run at least, and at most, for exposure to settle: the picture
  // is the first frame from |min_frames| on that libcamera says is converged,
  // or that ExposureSettler does where libcamera does not say.
  int min_frames{10};
  int max_frames{120};
};

// The libcamera camera manager, started on first use.
class StillCameras {
 public:
  static StillCameras& Get();
  ~StillCameras();
  StillCameras(const StillCameras&) = delete;
  StillCameras& operator=(const StillCameras&) = delete;

  // False if the manager could not start.
  bool Start();
  void Stop();
  [[nodiscard]] static std::string Version();
  [[nodiscard]] std::vector<StillCameraInfo> List() const;
  [[nodiscard]] std::optional<StillCameraInfo> Find(
      const std::string& id) const;

 private:
  StillCameras();
  friend class StillCamera;
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// A camera acquired for still pictures.
class StillCamera {
 public:
  // Acquires the camera |id|; null, with the reason in |error|, if it cannot.
  static std::unique_ptr<StillCamera> Open(const std::string& id,
                                           std::string* error);
  ~StillCamera();
  StillCamera(const StillCamera&) = delete;
  StillCamera& operator=(const StillCamera&) = delete;

  // Starts the camera, runs frames until exposure settles, copies the
  // picture and stops.  Blocks for up to a few seconds: call it off the
  // platform thread.  Empty, with the reason in |error|, on failure.
  std::optional<StillFrame> Capture(const StillOptions& options,
                                    std::string* error);

  // Ends a capture under way, from any thread, and refuses later ones.
  void Cancel();

 private:
  StillCamera();
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_LIBCAMERA_STILL_H_
