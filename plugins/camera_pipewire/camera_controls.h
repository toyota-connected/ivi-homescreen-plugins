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

#ifndef PLUGINS_CAMERA_PIPEWIRE_CAMERA_CONTROLS_H
#define PLUGINS_CAMERA_PIPEWIRE_CAMERA_CONTROLS_H

#include <cstdint>
#include <map>
#include <optional>
#include <vector>

struct spa_pod;

namespace camera_plugin {

// PipeWire gives a V4L2 camera's controls as properties numbered from
// SPA_PROP_START_CUSTOM by their V4L2 ids, but for a few it has properties of
// its own for.
constexpr uint32_t kCustomControls = 0x1000000;
// V4L2_CID_ZOOM_ABSOLUTE.
constexpr uint32_t kZoomAbsoluteControl = kCustomControls + 0x009a090d;
// V4L2_CID_EXPOSURE_AUTO, a menu of the V4L2_EXPOSURE_* modes.
constexpr uint32_t kAutoExposureControl = kCustomControls + 0x009a0901;
// V4L2_CID_EXPOSURE_ABSOLUTE, which PipeWire gives as SPA_PROP_exposure.
constexpr uint32_t kExposureControl = 0x20006;
constexpr uint32_t kExposureAbsoluteControl = kCustomControls + 0x009a0902;
// V4L2_CID_FOCUS_AUTO, continuous autofocus on or off.
constexpr uint32_t kAutoFocusControl = kCustomControls + 0x009a090c;

// The V4L2_EXPOSURE_* modes of kAutoExposureControl.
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

// A control a node describes in one of its PropInfo.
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
// The control |prop_info| describes, if it is one of these kinds.
std::optional<Control> ReadControl(const spa_pod* prop_info);
// The control with |id| in |controls|, if it is there and of |kind|.
const Control* FindControl(const std::vector<Control>& controls,
                           uint32_t id,
                           Control::Kind kind);
// The integer and bool values in |props|, one of a node's Props, by key.
std::map<uint32_t, int32_t> ReadControlValues(const spa_pod* props);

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

// Exposure offsets, in EV, are taken from -2 to 2 in thirds.  An offset scales
// the exposure time the camera had when it was locked.
constexpr double kMaxExposureOffset = 2.0;
constexpr double kExposureOffsetStep = 1.0 / 3.0;
// |offset| to the nearest step, kept in range.
double RoundExposureOffset(double offset);
// The exposure time for |offset| from |base|, rounded to the control's step
// and kept in its range.
int32_t ExposureValue(const ControlRange& range, int32_t base, double offset);

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_CAMERA_CONTROLS_H
