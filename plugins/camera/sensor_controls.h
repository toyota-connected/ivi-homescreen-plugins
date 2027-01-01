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

#ifndef PLUGINS_CAMERA_SENSOR_CONTROLS_H_
#define PLUGINS_CAMERA_SENSOR_CONTROLS_H_

#include <cstdint>
#include <mutex>
#include <optional>

#include <libcamera/controls.h>

#include "camera/camera_controls.h"

namespace camera_plugin {

// The controls of a camera whose sensor libcamera drives, such as a phone's.
// They go with each request, so what is set here is taken by the next ones.
// On any thread.
class SensorControls final : public CameraControls {
 public:
  // An exposure time in microseconds, and the sensor's gain with it.
  struct Exposure {
    double time{};
    double gain{};
  };
  // |from| brighter by |offset| EV: in time as far as |least| and |most| let
  // it, and the rest in gain.
  static Exposure Offset(const Exposure& from,
                         double offset,
                         const Exposure& least,
                         const Exposure& most);

  // What the camera takes, known once it is configured.  |frame_duration| is
  // the longest exposure time in microseconds, if there is one.
  void Configure(const libcamera::ControlInfoMap& infos,
                 std::optional<int64_t> frame_duration);
  // Puts what was set in a request's controls.
  void Apply(libcamera::ControlList& controls);
  // The exposure of a picture that came.
  void Told(const Exposure& exposure);

  double MaxZoom() override;
  const char* SetZoom(double level) override;
  const char* LockExposure(bool locked) override;
  bool TakesOffsets() override;
  const char* SetOffset(double offset) override;
  const char* LockFocus(bool locked) override;
  void Reset() override;

 private:
  // With |mutex_| held.
  [[nodiscard]] bool Has(const libcamera::ControlId& id) const;
  [[nodiscard]] bool OffsetsItself() const;
  [[nodiscard]] double MostZoom() const;

  std::mutex mutex_;
  libcamera::ControlInfoMap infos_;
  Exposure least_;
  Exposure most_;
  // The whole picture, and the smallest part of it, for the zoom.
  libcamera::Rectangle whole_;
  libcamera::Size smallest_;
  bool focuses_{};

  double zoom_{1.0};
  bool exposure_locked_{};
  bool focus_locked_{};
  double offset_{};
  // The last picture's exposure.
  std::optional<Exposure> last_;
  // The one it was locked at, and the offset that had.
  std::optional<Exposure> base_;
  double base_offset_{};
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_SENSOR_CONTROLS_H_
