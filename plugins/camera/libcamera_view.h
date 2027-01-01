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

#ifndef PLUGINS_CAMERA_LIBCAMERA_VIEW_H_
#define PLUGINS_CAMERA_LIBCAMERA_VIEW_H_

#include <memory>
#include <string>

#include <flutter/texture_registrar.h>

#include "camera/camera_controls.h"
#include "camera/camera_view.h"

namespace libcamera {
class Camera;
}  // namespace libcamera

namespace camera_plugin {

// A camera streaming from libcamera, shown by CameraView.  libcamera lets one
// view at a time have a camera: a second one fails to start.
class LibcameraView final : public CameraView {
 public:
  // |mode| is what FitMode() gave.  |camera| is null for one that is not there,
  // which fails to start.
  LibcameraView(flutter::TextureRegistrar* textures,
                std::shared_ptr<libcamera::Camera> camera,
                std::string id,
                const CameraMode& mode);
  ~LibcameraView() override;
  LibcameraView(const LibcameraView&) = delete;
  LibcameraView& operator=(const LibcameraView&) = delete;

  // |mode| in the size nearest to its own that |camera| gives.
  static CameraMode FitMode(libcamera::Camera& camera, CameraMode mode);

  [[nodiscard]] std::string camera_id() const override { return id_; }
  // Its zoom, exposure and focus.
  [[nodiscard]] CameraControls* controls() const;
  bool Start() override;
  void Stop() override;
  // The camera goes on, so that its exposure does.
  void PauseStream() const override;
  void ResumeStream() const override;

 private:
  struct Impl;

  // Why it did not, if it did not.
  const char* StartCamera();
  void StopCamera();

  std::string id_;
  std::unique_ptr<Impl> impl_;
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_LIBCAMERA_VIEW_H_
