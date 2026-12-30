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

#ifndef PLUGINS_CAMERA_DEVICE_ORIENTATION_H_
#define PLUGINS_CAMERA_DEVICE_ORIENTATION_H_

#include <functional>
#include <memory>
#include <optional>
#include <string_view>

#include "picture.h"

namespace camera_plugin {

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

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_DEVICE_ORIENTATION_H_
