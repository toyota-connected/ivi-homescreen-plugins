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

#include "node_controls.h"

#include "camera_controls.h"
#include "logging/logging.h"
#include "pipewire_graph.h"

namespace camera_plugin {

std::vector<Control> NodeControls::List() {
  auto listed = pipewire_graph::instance().getNodeControls(node_);
  if (!listed) {
    return {};
  }
  own_exposure_key_ =
      FindControl(*listed, kExposureControl, Control::Kind::kRange) != nullptr;
  std::vector<Control> controls;
  for (Control& control : *listed) {
    if (control.id == kExposureControl) {
      control.id = kExposureAbsolute;
    } else if (control.id > kCustomControls) {
      control.id -= kCustomControls;
    } else {
      continue;
    }
    controls.push_back(control);
  }
  return controls;
}

uint32_t NodeControls::Key(const Control& control) const {
  return control.id == kExposureAbsolute && own_exposure_key_
             ? kExposureControl
             : kCustomControls + control.id;
}

std::optional<int32_t> NodeControls::Value(const Control& control) {
  const auto values = pipewire_graph::instance().getNodeValues(node_);
  if (!values) {
    return std::nullopt;
  }
  const auto it = values->find(Key(control));
  return it != values->end() ? std::optional(it->second) : std::nullopt;
}

bool NodeControls::Set(const Control& control, const int32_t value) {
  ihs::log::debug("[camera_plugin] node {}: {:#x} to {}", node_, control.id,
                  value);
  return pipewire_graph::instance().setNodeControl(node_, Key(control), value,
                                                   control.kind);
}

}  // namespace camera_plugin
