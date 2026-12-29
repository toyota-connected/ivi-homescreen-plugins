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
#include <optional>

struct spa_pod;

namespace camera_plugin {

// PipeWire gives a V4L2 camera's controls as properties numbered from
// SPA_PROP_START_CUSTOM by their V4L2 ids: V4L2_CID_ZOOM_ABSOLUTE here.
constexpr uint32_t kZoomAbsoluteControl = 0x1000000 + 0x009a090d;

// An integer control: what it takes, and what it starts at.
struct ControlRange {
  int32_t min{};
  int32_t max{};
  int32_t step{1};
  int32_t def{};
};

// The control |id| describes in |prop_info|, one of a node's PropInfo, if it is
// an integer one with a range.
struct IntControl {
  uint32_t id{};
  ControlRange range;
};
std::optional<IntControl> ReadIntControl(const spa_pod* prop_info);

// The zoom levels the platform interface uses, from 1.0, none, for a zoom
// control of |range|.  Where its least is above 0 the levels are its values
// over the least, so the MX Brio's 100 to 400 is 1.0 to 4.0, as UVC's are
// focal lengths; else, with no scale given, 1.0 to 4.0 across the range.
double MaxZoomLevel(const ControlRange& range);
// The control's value for |level|, rounded to its step and kept in range.
int32_t ZoomValue(const ControlRange& range, double level);

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_CAMERA_CONTROLS_H
