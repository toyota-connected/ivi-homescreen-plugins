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

#ifndef PLUGINS_COMMON_CAMERA_CAMERA_NAMES_H
#define PLUGINS_COMMON_CAMERA_CAMERA_NAMES_H

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace camera_plugin {

// A camera as its plugin lists it.
struct CameraNode {
  uint32_t id{};
  // Where it is plugged in, unreadable: PipeWire's node.name, libcamera's id.
  std::string name;
  // Such as "MX Brio (V4L2)": PipeWire's node.description, libcamera's model.
  std::string description;
};

struct NamedCamera {
  uint32_t id{};
  std::string name;
};

// The names the app is given, in the order of |cameras|: each camera's
// description, or its |name| or number where it has none.  Cameras that
// share one get " (2)", " (3)" and so on, in the order of their |name|, so
// that each keeps its name when it is plugged in again at the same place.
std::vector<NamedCamera> NameCameras(const std::vector<CameraNode>& cameras);

// The one |name| stands for among |cameras|: a name NameCameras gave, or an
// |id|, as callers before these names give.
std::optional<uint32_t> FindCamera(const std::vector<CameraNode>& cameras,
                                   const std::string& name);

}  // namespace camera_plugin

#endif  // PLUGINS_COMMON_CAMERA_CAMERA_NAMES_H
