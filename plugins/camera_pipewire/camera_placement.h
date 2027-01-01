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

#ifndef PLUGINS_CAMERA_PIPEWIRE_CAMERA_PLACEMENT_H
#define PLUGINS_CAMERA_PIPEWIRE_CAMERA_PLACEMENT_H

#include <cstdint>
#include <optional>
#include <string_view>

#include "camera/device_orientation.h"

namespace camera_plugin {

// The platform interface's CameraLensDirection.
enum class LensDirection { kFront, kBack, kExternal };

struct CameraPlacement {
  LensDirection lens_direction = LensDirection::kExternal;
  // The clockwise turn that makes pictures upright, as the platform
  // interface's sensorOrientation.
  int32_t sensor_orientation = 0;
};

// Where a camera faces and how it is turned, from the
// api.libcamera.location and api.libcamera.rotation that PipeWire gives on
// a libcamera device, empty where there are none.  Only libcamera knows
// front or back, from the firmware; any other camera, a USB one through V4L2
// among them, is external.  libcamera's rotation is the counterclockwise turn
// that makes pictures upright, so 90 is 270 here.  One that is not 0, 90, 180
// or 270 is taken as 0.
CameraPlacement PlaceCamera(std::string_view location,
                            std::string_view rotation);

// The counterclockwise turn that makes a picture upright, for an app that
// |locked| the capture orientation, or else for the way the device is held,
// |held|, where that is known.
//
// A camera mounted sideways is on a device made to be held in portrait, any
// other on one in landscape: there landscapeRight, which camera_linux always
// reports, is no turn.  How the device is held says nothing of an external
// camera.  libcamera flips a sensor mounted upside down itself, but cannot
// turn one mounted sideways.
int PictureTurn(const CameraPlacement& placement,
                std::optional<plugin_common_camera::DeviceOrientation> locked,
                std::optional<plugin_common_camera::DeviceOrientation> held);

// How a device is held as the app is told it, from |held|, what its
// accelerometer gives.  A device made for landscape, whose built-in cameras
// are not mounted sideways, is at landscapeRight when held as it is made to
// be.  Locking the capture to this orientation turns pictures as |held| does.
plugin_common_camera::DeviceOrientation ReportedOrientation(
    bool made_for_portrait,
    plugin_common_camera::DeviceOrientation held);

// "front", "back" or "external", as camera_linux reads it.
const char* LensDirectionName(LensDirection direction);

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_CAMERA_PLACEMENT_H
