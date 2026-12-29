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

#include "camera_names.h"

#include <algorithm>
#include <charconv>
#include <map>

namespace camera_plugin {

namespace {

std::string Label(const CameraNode& camera) {
  if (!camera.description.empty()) {
    return camera.description;
  }
  if (!camera.name.empty()) {
    return camera.name;
  }
  return std::to_string(camera.id);
}

}  // namespace

std::vector<NamedCamera> NameCameras(const std::vector<CameraNode>& cameras) {
  // The cameras that share each label, by index.
  std::map<std::string, std::vector<size_t>> by_label;
  for (size_t i = 0; i < cameras.size(); ++i) {
    by_label[Label(cameras[i])].push_back(i);
  }
  std::vector<NamedCamera> named(cameras.size());
  for (auto& [label, indices] : by_label) {
    std::sort(indices.begin(), indices.end(),
              [&cameras](const size_t a, const size_t b) {
                if (cameras[a].name != cameras[b].name) {
                  return cameras[a].name < cameras[b].name;
                }
                return cameras[a].id < cameras[b].id;
              });
    for (size_t k = 0; k < indices.size(); ++k) {
      const CameraNode& camera = cameras[indices[k]];
      named[indices[k]] = {
          camera.id,
          k == 0 ? label : label + " (" + std::to_string(k + 1) + ")"};
    }
  }
  return named;
}

std::optional<uint32_t> FindCamera(const std::vector<CameraNode>& cameras,
                                   const std::string& name) {
  for (const NamedCamera& camera : NameCameras(cameras)) {
    if (camera.name == name) {
      return camera.id;
    }
  }
  uint32_t id = 0;
  const char* const end = name.data() + name.size();
  if (const auto parsed = std::from_chars(name.data(), end, id);
      parsed.ec == std::errc() && parsed.ptr == end &&
      std::any_of(cameras.begin(), cameras.end(),
                  [id](const CameraNode& camera) { return camera.id == id; })) {
    return id;
  }
  return std::nullopt;
}

}  // namespace camera_plugin
