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

#ifndef PLUGINS_CAMERA_PIPEWIRE_NODE_CONTROLS_H
#define PLUGINS_CAMERA_PIPEWIRE_NODE_CONTROLS_H

#include <cstdint>
#include <optional>
#include <vector>

#include "camera/device_controls.h"

namespace camera_plugin {

// The V4L2 controls that PipeWire passes on for a camera's node.
class NodeControls final : public ControlDevice {
 public:
  explicit NodeControls(const uint32_t node) : node_(node) {}

  std::vector<Control> List() override;
  std::optional<int32_t> Value(const Control& control) override;
  bool Set(const Control& control, int32_t value) override;

 private:
  // PipeWire's key for a control: for the exposure time the one the node
  // listed.
  [[nodiscard]] uint32_t Key(const Control& control) const;

  uint32_t node_;
  bool own_exposure_key_{};
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_NODE_CONTROLS_H
