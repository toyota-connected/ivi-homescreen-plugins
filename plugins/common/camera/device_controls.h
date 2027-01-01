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

#ifndef PLUGINS_COMMON_CAMERA_DEVICE_CONTROLS_H
#define PLUGINS_COMMON_CAMERA_DEVICE_CONTROLS_H

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "camera_controls.h"

namespace camera_plugin {

// V4L2's ids of the controls used here.
// V4L2_CID_ZOOM_ABSOLUTE.
constexpr uint32_t kZoomAbsolute = 0x009a090d;
// V4L2_CID_EXPOSURE_AUTO, a menu of the V4L2_EXPOSURE_* modes.
constexpr uint32_t kAutoExposure = 0x009a0901;
// V4L2_CID_EXPOSURE_ABSOLUTE.
constexpr uint32_t kExposureAbsolute = 0x009a0902;
// V4L2_CID_FOCUS_AUTO, continuous autofocus on or off.
constexpr uint32_t kAutoFocus = 0x009a090c;

// The V4L2_EXPOSURE_* modes of kAutoExposure.
enum ExposureMenu : int32_t {
  kExposureAuto = 0,
  kExposureManual = 1,
  kExposureShutterPriority = 2,
  kExposureAperturePriority = 3,
};

// An integer control: what it takes, and what it starts at.
struct ControlRange {
  int32_t min{};
  int32_t max{};
  int32_t step{1};
  int32_t def{};
};

// A control a camera has.
struct Control {
  enum class Kind {
    kRange,  // An integer from |range|.
    kBool,   // Off or on, 0 or 1, defaulting to |range.def|.
    kMenu,   // One of the integers in |menu|, defaulting to |range.def|.
  };
  uint32_t id{};
  Kind kind{Kind::kRange};
  ControlRange range;
  std::vector<int32_t> menu;
};
// The control with |id| in |controls|, if it is there and of |kind|.
const Control* FindControl(const std::vector<Control>& controls,
                           uint32_t id,
                           Control::Kind kind);

// The zoom levels the platform interface uses, from 1.0, none, for a zoom
// control of |range|.  Where its least is above 0 the levels are its values
// over the least, so the MX Brio's 100 to 400 is 1.0 to 4.0, as UVC's are
// focal lengths; else, with no scale given, 1.0 to 4.0 across the range.
double MaxZoomLevel(const ControlRange& range);
// The control's value for |level|, rounded to its step and kept in range.
int32_t ZoomValue(const ControlRange& range, double level);

// The modes of an auto exposure menu that let the camera choose its exposure,
// and that fix it: the first it has of aperture priority, auto and shutter
// priority, and manual.
std::optional<int32_t> AutoExposureMode(const Control& menu);
std::optional<int32_t> ManualExposureMode(const Control& menu);

// The exposure time for |offset| from |base|, rounded to the control's step
// and kept in its range.
int32_t ExposureValue(const ControlRange& range, int32_t base, double offset);

// Where a V4L2 camera's controls are read and set: the device itself, or what
// stands before it.  Controls are by V4L2's ids.
class ControlDevice {
 public:
  virtual ~ControlDevice() = default;
  // Empty where it has none or does not answer.
  virtual std::vector<Control> List() = 0;
  // The value |control| has now, if it is known.
  virtual std::optional<int32_t> Value(const Control& control) = 0;
  virtual bool Set(const Control& control, int32_t value) = 0;

 protected:
  ControlDevice() = default;
  ControlDevice(const ControlDevice&) = default;
  ControlDevice& operator=(const ControlDevice&) = default;
};

// The controls of a V4L2 camera, most of them USB ones.
class DeviceControls final : public CameraControls {
 public:
  explicit DeviceControls(std::unique_ptr<ControlDevice> device);

  double MaxZoom() override;
  const char* SetZoom(double level) override;
  const char* LockExposure(bool locked) override;
  bool TakesOffsets() override;
  const char* SetOffset(double offset) override;
  const char* LockFocus(bool locked) override;
  void Reset() override;

 private:
  std::unique_ptr<ControlDevice> device_;
  bool locked_{};
  // The exposure time it was locked at, and the offset from that.
  int32_t base_{};
  double offset_{};
};

}  // namespace camera_plugin

#endif  // PLUGINS_COMMON_CAMERA_DEVICE_CONTROLS_H
