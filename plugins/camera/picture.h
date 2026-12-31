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

#ifndef PLUGINS_CAMERA_PICTURE_H_
#define PLUGINS_CAMERA_PICTURE_H_

#include <cstdio>
#include <optional>
#include <string>
#include <string_view>

#include "libcamera_still.h"

namespace camera_plugin {

// The platform interface's device orientations.
enum class DeviceOrientation {
  kPortraitUp,
  kLandscapeLeft,
  kPortraitDown,
  kLandscapeRight,
};

// From and to the names the platform interface sends ("portraitUp", ...).
std::optional<DeviceOrientation> ParseDeviceOrientation(std::string_view name);
const char* DeviceOrientationName(DeviceOrientation orientation);

// How far the device is turned clockwise from portrait up.  As Flutter has
// it, landscapeLeft is the device turned a quarter counterclockwise (270),
// landscapeRight a quarter clockwise (90).
int ClockwiseDegrees(DeviceOrientation orientation);

// The counterclockwise turn that makes a picture upright for a device held
// in |orientation|, from libcamera's |sensor_rotation|.  A front camera faces
// the other way, so turning the device turns its pictures the other way.
int PictureRotation(int sensor_rotation,
                    bool front,
                    DeviceOrientation orientation);

// The platform interface's sensorOrientation: the clockwise turn that makes
// pictures upright on the device in its natural orientation.
int SensorOrientation(int sensor_rotation);

// The mean of the picture's luma, 0 to 255.
double LumaMean(const StillFrame& frame);

// Whether a picture of this mean luma was taken in too little light, for the
// auto flash.  Auto exposure holds the brightness at about the same level in
// good light and in poor, so |gain|, in times the sensor's lowest, must be
// raised as well.  Without a gain it is dark when exposure fell well short of
// that level.
bool IsDark(double luma, std::optional<double> gain);

// Writes |frame| as a JPEG, turned |rotation| degrees counterclockwise (0,
// 90, 180 or 270).  False, with the reason in |error|, on failure.
bool WritePictureJpeg(std::FILE* out,
                      const StillFrame& frame,
                      int rotation,
                      int quality,
                      std::string* error);

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PICTURE_H_
