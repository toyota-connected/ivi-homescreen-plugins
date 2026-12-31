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

#ifndef PLUGINS_COMMON_CAMERA_DEVICE_ORIENTATION_H_
#define PLUGINS_COMMON_CAMERA_DEVICE_ORIENTATION_H_

#include <functional>
#include <memory>
#include <optional>
#include <string_view>

namespace plugin_common_camera {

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
// The same for a device turned |device_clockwise| degrees from its natural
// orientation.
int PictureRotation(int sensor_rotation, bool front, int device_clockwise);

// The platform interface's sensorOrientation: the clockwise turn that makes
// pictures upright on the device in its natural orientation.
int SensorOrientation(int sensor_rotation);

// The device orientation from iio-sensor-proxy's accelerometer: "normal",
// "bottom-up", "left-up" or "right-up".  Empty for "undefined" and anything
// else.  A device turned a quarter clockwise has its left side up.
std::optional<DeviceOrientation> ParseSensorOrientation(std::string_view name);

// Watches iio-sensor-proxy on the system bus, on a thread of its own, and
// gives each new orientation to |on_change| on that thread.  Without the
// service or an accelerometer it gives nothing.
class DeviceOrientationWatcher {
 public:
  using OnChange = std::function<void(DeviceOrientation)>;
  explicit DeviceOrientationWatcher(OnChange on_change);
  ~DeviceOrientationWatcher();
  DeviceOrientationWatcher(const DeviceOrientationWatcher&) = delete;
  DeviceOrientationWatcher& operator=(const DeviceOrientationWatcher&) = delete;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace plugin_common_camera

#endif  // PLUGINS_COMMON_CAMERA_DEVICE_ORIENTATION_H_
