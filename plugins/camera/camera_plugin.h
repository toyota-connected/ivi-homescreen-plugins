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

#ifndef PLUGINS_CAMERA_CAMERA_PLUGIN_H_
#define PLUGINS_CAMERA_CAMERA_PLUGIN_H_

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <flutter/plugin_registrar_homescreen.h>

#include "camera/camera_host.h"
#include "libcamera_list.h"

namespace camera_plugin {

// The cameras libcamera lists.
class CameraPlugin final : public CameraHost {
 public:
  static void RegisterWithRegistrar(flutter::PluginRegistrarDesktop* registrar);
  explicit CameraPlugin(flutter::PluginRegistrarDesktop* registrar);
  ~CameraPlugin() override;

  CameraPlugin(const CameraPlugin&) = delete;
  CameraPlugin& operator=(const CameraPlugin&) = delete;

 protected:
  std::vector<Camera> ListCameras() override;
  std::optional<Camera> FindCameraNamed(const std::string& name) override;
  std::optional<std::vector<CameraOffer>> Offers(
      const std::string& id) override;
  std::shared_ptr<CameraView> MakeView(const std::string& id,
                                       const CameraMode& mode) override;
  CameraControls* Controls(const CameraView& view) override;
  std::unique_ptr<SoundSource> MakeSound() override;
  // Starts libcamera, which takes a moment: not before an app uses a camera.
  bool Connect() override { return cameras_.Start(); }

 private:
  LibcameraList cameras_;
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_CAMERA_PLUGIN_H_
