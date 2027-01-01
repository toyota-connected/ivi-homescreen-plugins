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

#ifndef PLUGINS_CAMERA_V4L2_CONTROLS_H_
#define PLUGINS_CAMERA_V4L2_CONTROLS_H_

#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "camera/device_controls.h"

namespace camera_plugin {

// The controls of a USB camera, set on its V4L2 device.  libcamera has no zoom
// or focus for these, and does not tell the exposure they chose.  The device
// takes them while libcamera streams from it.
class V4l2Controls final : public ControlDevice {
 public:
  // Takes |fd|, which it closes.  Null if it is not a USB camera's.
  static std::unique_ptr<V4l2Controls> Make(int fd);
  ~V4l2Controls() override;
  V4l2Controls(const V4l2Controls&) = delete;
  V4l2Controls& operator=(const V4l2Controls&) = delete;

  std::vector<Control> List() override;
  std::optional<int32_t> Value(const Control& control) override;
  bool Set(const Control& control, int32_t value) override;

 private:
  explicit V4l2Controls(const int fd) : fd_(fd) {}

  int fd_;
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_V4L2_CONTROLS_H_
