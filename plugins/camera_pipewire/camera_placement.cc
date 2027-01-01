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

#include "camera_placement.h"

namespace camera_plugin {

CameraPlacement PlaceCamera(const std::string_view location,
                            const std::string_view rotation) {
  CameraPlacement placement;
  if (location == "front") {
    placement.lens_direction = LensDirection::kFront;
  } else if (location == "back") {
    placement.lens_direction = LensDirection::kBack;
  }
  // libcamera's is counterclockwise.
  if (rotation == "90") {
    placement.sensor_orientation = 270;
  } else if (rotation == "180") {
    placement.sensor_orientation = 180;
  } else if (rotation == "270") {
    placement.sensor_orientation = 90;
  }
  return placement;
}

int PictureTurn(
    const CameraPlacement& placement,
    const std::optional<plugin_common_camera::DeviceOrientation> locked,
    const std::optional<plugin_common_camera::DeviceOrientation> held) {
  const bool sideways = placement.sensor_orientation % 180 != 0;
  int device = 0;
  if (locked) {
    device =
        plugin_common_camera::ClockwiseDegrees(*locked) -
        (sideways
             ? 0
             : plugin_common_camera::ClockwiseDegrees(
                   plugin_common_camera::DeviceOrientation::kLandscapeRight));
  } else if (held && placement.lens_direction != LensDirection::kExternal) {
    // From the accelerometer, whose "normal" is the way the device is made to
    // be held, portrait or landscape.
    device = plugin_common_camera::ClockwiseDegrees(*held);
  }
  return plugin_common_camera::PictureRotation(
      sideways ? 360 - placement.sensor_orientation : 0,
      placement.lens_direction == LensDirection::kFront, device);
}

plugin_common_camera::DeviceOrientation ReportedOrientation(
    const bool made_for_portrait,
    const plugin_common_camera::DeviceOrientation held) {
  using plugin_common_camera::DeviceOrientation;
  if (made_for_portrait) {
    return held;
  }
  switch (held) {
    case DeviceOrientation::kPortraitUp:
      return DeviceOrientation::kLandscapeRight;
    case DeviceOrientation::kLandscapeRight:
      return DeviceOrientation::kPortraitDown;
    case DeviceOrientation::kPortraitDown:
      return DeviceOrientation::kLandscapeLeft;
    case DeviceOrientation::kLandscapeLeft:
      break;
  }
  return DeviceOrientation::kPortraitUp;
}

const char* LensDirectionName(const LensDirection direction) {
  switch (direction) {
    case LensDirection::kFront:
      return "front";
    case LensDirection::kBack:
      return "back";
    case LensDirection::kExternal:
      break;
  }
  return "external";
}

}  // namespace camera_plugin
