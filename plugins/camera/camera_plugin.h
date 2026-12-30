/*
 * Copyright 2020-2024 Toyota Connected North America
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

#ifndef FLUTTER_PLUGIN_CAMERA_PLUGIN_H_
#define FLUTTER_PLUGIN_CAMERA_PLUGIN_H_

#include <flutter/method_channel.h>
#include <flutter/plugin_registrar.h>

#include <functional>
#include <memory>
#include <optional>

#include "camera_context.h"
#include "device_orientation.h"
#include "flash_led.h"

#include "event_channel.h"
#include "messages.h"

#include <flutter/plugin_registrar.h>

namespace camera_plugin {

class CameraPlugin final : public flutter::Plugin, public CameraApi {
 public:
  static void RegisterWithRegistrar(flutter::PluginRegistrar* registrar);

  CameraPlugin(flutter::PluginRegistrar* plugin_registrar,
               flutter::BinaryMessenger* messenger);

  ~CameraPlugin() override;

  void availableCameras(
      std::function<void(ErrorOr<flutter::EncodableList> reply)> result)
      override;
  void create(const flutter::EncodableMap& args,
              std::function<void(ErrorOr<flutter::EncodableMap> reply)> result)
      override;
  void initialize(
      const flutter::EncodableMap& args,
      std::function<void(ErrorOr<std::string> reply)> result) override;
  void takePicture(
      const flutter::EncodableMap& args,
      std::function<void(ErrorOr<std::string> reply)> result) override;
  void startVideoRecording(
      const flutter::EncodableMap& args,
      std::function<void(std::optional<FlutterError> reply)> result) override;
  void pauseVideoRecording(
      const flutter::EncodableMap& args,
      std::function<void(std::optional<FlutterError> reply)> result) override;
  void resumeVideoRecording(
      const flutter::EncodableMap& args,
      std::function<void(std::optional<FlutterError> reply)> result) override;
  void stopVideoRecording(
      const flutter::EncodableMap& args,
      std::function<void(ErrorOr<std::string> reply)> result) override;
  void pausePreview(const flutter::EncodableMap& args,
                    std::function<void(ErrorOr<double> reply)> result) override;
  void resumePreview(
      const flutter::EncodableMap& args,
      std::function<void(ErrorOr<double> reply)> result) override;
  void lockCaptureOrientation(
      const flutter::EncodableMap& args,
      std::function<void(ErrorOr<std::string>)> result) override;
  void unlockCaptureOrientation(
      const flutter::EncodableMap& args,
      std::function<void(ErrorOr<std::string>)> result) override;
  void setFlashMode(
      const flutter::EncodableMap& args,
      std::function<void(std::optional<FlutterError> reply)> result) override;
  void setFocusMode(
      const flutter::EncodableMap& args,
      std::function<void(std::optional<FlutterError> reply)> result) override;
  void setExposureMode(
      const flutter::EncodableMap& args,
      std::function<void(std::optional<FlutterError> reply)> result) override;
  void getExposureOffsetStepSize(
      const flutter::EncodableMap& args,
      std::function<void(ErrorOr<double> reply)> result) override;
  void setExposurePoint(
      const flutter::EncodableMap& args,
      std::function<void(std::optional<FlutterError> reply)> result) override;
  void setFocusPoint(
      const flutter::EncodableMap& args,
      std::function<void(std::optional<FlutterError> reply)> result) override;
  void setExposureOffset(
      const flutter::EncodableMap& args,
      std::function<void(ErrorOr<double> reply)> result) override;
  void getMinExposureOffset(
      const flutter::EncodableMap& args,
      std::function<void(ErrorOr<double> reply)> result) override;
  void getMaxExposureOffset(
      const flutter::EncodableMap& args,
      std::function<void(ErrorOr<double> reply)> result) override;
  void getMaxZoomLevel(
      const flutter::EncodableMap& args,
      std::function<void(ErrorOr<double> reply)> result) override;
  void getMinZoomLevel(
      const flutter::EncodableMap& args,
      std::function<void(ErrorOr<double> reply)> result) override;
  void dispose(
      const flutter::EncodableMap& args,
      std::function<void(std::optional<FlutterError> reply)> result) override;

  // Disallow copy and assign.
  CameraPlugin(const CameraPlugin&) = delete;
  CameraPlugin& operator=(const CameraPlugin&) = delete;

 private:
  flutter::PluginRegistrar* registrar_{};
  flutter::BinaryMessenger* messenger_;
  std::map<std::string,
           std::unique_ptr<flutter::EventChannel<flutter::EncodableValue>>>
      event_channels_;
  std::map<std::string, std::unique_ptr<flutter::StreamHandler<>>>
      stream_handlers_;

  // The flash LED, for the back cameras.
  std::optional<FlashLed> flash_;
  // How the device is held: portrait up without an accelerometer.
  DeviceOrientation device_orientation_{DeviceOrientation::kPortraitUp};
  std::unique_ptr<flutter::MethodChannel<>> device_channel_;
  std::unique_ptr<DeviceOrientationWatcher> orientation_watcher_;

  // Runs |task| on the platform thread later.  Dropped once this plugin is
  // gone.
  static void Post(std::function<void()> task);
  static void RunTasks(void* user_data);
  void OnDeviceOrientation(DeviceOrientation orientation);
  // Claims the accelerometer, once: at the first create.
  void WatchDeviceOrientation();

  std::string RegisterEventChannel(
      const std::string& prefix,
      const std::string& uid,
      std::unique_ptr<flutter::StreamHandler<flutter::EncodableValue>> handler);
};
}  // namespace camera_plugin

#endif  // FLUTTER_PLUGIN_CAMERA_PLUGIN_H_