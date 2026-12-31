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
