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

#ifndef PLUGINS_CAMERA_LIBCAMERA_LIST_H_
#define PLUGINS_CAMERA_LIBCAMERA_LIST_H_

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "camera/camera_modes.h"

namespace libcamera {
class Camera;
class CameraManager;
}  // namespace libcamera

namespace camera_plugin {

// A camera libcamera lists.
struct LibcameraInfo {
  std::string id;
  // Such as "MX Brio" or "imx258".
  std::string model;
  // "front", "back", or empty for an external one.
  std::string location;
  // libcamera's Rotation: the counterclockwise turn that makes its pictures
  // upright.
  int rotation{};
};

// The cameras libcamera has.  On one thread.
class LibcameraList {
 public:
  LibcameraList();
  // After every camera got from it is stopped and let go.
  ~LibcameraList();
  LibcameraList(const LibcameraList&) = delete;
  LibcameraList& operator=(const LibcameraList&) = delete;

  // Starts libcamera, unless it runs.  False if it cannot.
  bool Start();
  [[nodiscard]] std::vector<LibcameraInfo> List() const;
  // Null if there is none by this id.
  [[nodiscard]] std::shared_ptr<libcamera::Camera> Get(
      const std::string& id) const;
  // The sizes it gives in the formats that can be shown.
  static std::vector<CameraOffer> Offers(const libcamera::Camera& camera);

 private:
  std::unique_ptr<libcamera::CameraManager> manager_;
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_LIBCAMERA_LIST_H_
