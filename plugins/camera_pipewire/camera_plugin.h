/*
 * Copyright 2020-2025 Toyota Connected North America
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

#ifndef PLUGINS_CAMERA_PIPEWIRE_CAMERA_PLUGIN_H
#define PLUGINS_CAMERA_PIPEWIRE_CAMERA_PLUGIN_H

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <flutter/plugin_registrar_homescreen.h>

#include "camera/camera_host.h"
#include "camera_controls.h"

namespace camera_plugin {

// The cameras PipeWire lists, with their controls.
class CameraPlugin final : public CameraHost {
 public:
  static void RegisterWithRegistrar(flutter::PluginRegistrarDesktop* registrar);
  explicit CameraPlugin(flutter::PluginRegistrarDesktop* registrar);
  ~CameraPlugin() override;

  ErrorOr<double> GetMinZoomLevel(int64_t texture_id) override;
  ErrorOr<double> GetMaxZoomLevel(int64_t texture_id) override;
  std::optional<FlutterError> SetZoomLevel(int64_t texture_id,
                                           double zoom) override;
  std::optional<FlutterError> SetExposureLocked(int64_t texture_id,
                                                bool locked) override;
  ErrorOr<double> GetMinExposureOffset(int64_t texture_id) override;
  ErrorOr<double> GetMaxExposureOffset(int64_t texture_id) override;
  ErrorOr<double> GetExposureOffsetStepSize(int64_t texture_id) override;
  ErrorOr<double> SetExposureOffset(int64_t texture_id, double offset) override;
  std::optional<FlutterError> SetFocusLocked(int64_t texture_id,
                                             bool locked) override;

  CameraPlugin(const CameraPlugin&) = delete;
  CameraPlugin& operator=(const CameraPlugin&) = delete;

 protected:
  std::vector<Camera> ListCameras() override;
  std::optional<Camera> FindCameraNamed(const std::string& name) override;
  std::optional<std::vector<CameraOffer>> Offers(
      const std::string& id) override;
  std::shared_ptr<CameraView> MakeView(const std::string& id,
                                       const CameraMode& mode) override;
  // Connects to PipeWire if there is no connection, or if its server has gone.
  bool Connect() override;
  void ResetControls(int64_t texture_id) override;
  std::unique_ptr<SoundSource> MakeSound() override;

 private:
  // The zoom control of the camera on |texture_id|, and its node in |node|.
  // A range of one value where it has none; empty if there is no such
  // camera.
  std::optional<ControlRange> ZoomRange(int64_t texture_id, uint32_t* node);
  // The controls of the camera on |texture_id|, and its node in |node|.  None
  // where it has none or PipeWire does not answer; empty if there is no such
  // camera.
  std::optional<std::vector<Control>> Controls(int64_t texture_id,
                                               uint32_t* node);
  // A camera's exposure controls: an auto exposure menu and an exposure time.
  struct ExposureControls {
    const Control* menu{};
    const Control* time{};
    // Whether it can be locked and offset.
    [[nodiscard]] bool offsets() const;
  };
  static ExposureControls FindExposureControls(
      const std::vector<Control>& controls);

  // Per camera node: whether its exposure is locked, the exposure time it was
  // locked at, and the offset from that.
  struct ExposureState {
    bool locked{};
    int32_t base{};
    double offset{};
  };
  std::map<uint32_t, ExposureState> exposure_;
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_CAMERA_PLUGIN_H
