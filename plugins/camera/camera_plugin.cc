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

#include "camera_plugin.h"

#include <memory>
#include <mutex>
#include <vector>

#include <flutter/standard_method_codec.h>
#include <ihs/platform_view.h>

#include "camera_context.h"
#include "libcamera_still.h"

#include "plugins/common/common.h"

using namespace plugin_common;

namespace camera_plugin {

namespace {

std::vector<std::shared_ptr<CameraContext>> g_cameras;

// The plugin tasks are run for, and the tasks waiting.
std::mutex g_tasks_mutex;
CameraPlugin* g_plugin{};
std::vector<std::function<void()>> g_tasks;

// Whether work can be handed back to this thread later.  It cannot with a
// shell that predates the call.
bool CanPostToPlatformThread() {
  return ihs_pv_post_platform_task != nullptr &&
         ihs_pv_is_platform_thread != nullptr &&
         ihs_pv_is_platform_thread() == 1;
}

// The camera a camera id names, or null: for an id that was never handed out
// and for one that was disposed.  An id is its slot's index plus one, and a
// slot is kept once its camera is gone so that later ids stay put.
std::shared_ptr<CameraContext> FindCamera(const int32_t camera_id) {
  if (camera_id < 1 || static_cast<size_t>(camera_id) > g_cameras.size()) {
    return nullptr;
  }
  return g_cameras[static_cast<size_t>(camera_id) - 1];
}

// The int32 |key| of |args|, or 0.
int32_t IntArg(const flutter::EncodableMap& args, const char* key) {
  const auto it = args.find(flutter::EncodableValue(key));
  if (it != args.end() && std::holds_alternative<int32_t>(it->second)) {
    return std::get<int32_t>(it->second);
  }
  return 0;
}

// The string |key| of |args|, or empty.
std::string StringArg(const flutter::EncodableMap& args, const char* key) {
  const auto it = args.find(flutter::EncodableValue(key));
  if (it != args.end() && std::holds_alternative<std::string>(it->second)) {
    return std::get<std::string>(it->second);
  }
  return {};
}

}  // namespace

// Says so rather than let an app take it that a file was saved.
static FlutterError RecordingNotImplemented() {
  return FlutterError("not_implemented",
                      "Recording a video is not implemented.");
}

// static
void CameraPlugin::RegisterWithRegistrar(flutter::PluginRegistrar* registrar) {
  auto plugin =
      std::make_unique<CameraPlugin>(registrar, registrar->messenger());
  SetUp(registrar->messenger(), plugin.get());
  registrar->AddPlugin(std::move(plugin));
}

CameraPlugin::CameraPlugin(flutter::PluginRegistrar* plugin_registrar,
                           flutter::BinaryMessenger* messenger)
    : registrar_(plugin_registrar),
      messenger_(messenger),
      flash_(FlashLed::Find()) {
  if (!StillCameras::Get().Start()) {
    ihs::log::critical("[camera_plugin] libcamera did not start");
  }
  device_channel_ = std::make_unique<flutter::MethodChannel<>>(
      messenger_, "flutter.io/cameraPlugin/device",
      &flutter::StandardMethodCodec::GetInstance());
  {
    const std::lock_guard lock(g_tasks_mutex);
    g_plugin = this;
  }
}

void CameraPlugin::WatchDeviceOrientation() {
  // Tasks can be posted from any thread; whether they can be waited for is
  // asked where it matters.
  if (orientation_watcher_ || ihs_pv_post_platform_task == nullptr) {
    return;
  }
  orientation_watcher_ = std::make_unique<DeviceOrientationWatcher>(
      [](const DeviceOrientation orientation) {
        Post([orientation] {
          if (g_plugin != nullptr) {
            g_plugin->OnDeviceOrientation(orientation);
          }
        });
      });
}

CameraPlugin::~CameraPlugin() {
  {
    const std::lock_guard lock(g_tasks_mutex);
    g_plugin = nullptr;
    g_tasks.clear();
  }
  orientation_watcher_.reset();
  // The cameras are released while their manager still runs.
  g_cameras.clear();
  StillCameras::Get().Stop();
}

// static
void CameraPlugin::Post(std::function<void()> task) {
  {
    const std::lock_guard lock(g_tasks_mutex);
    if (g_plugin == nullptr) {
      return;
    }
    g_tasks.push_back(std::move(task));
  }
  ihs_pv_post_platform_task(&CameraPlugin::RunTasks, nullptr);
}

// static
void CameraPlugin::RunTasks(void* /* user_data */) {
  std::vector<std::function<void()>> tasks;
  {
    const std::lock_guard lock(g_tasks_mutex);
    tasks.swap(g_tasks);
  }
  for (auto& task : tasks) {
    task();
  }
}

void CameraPlugin::OnDeviceOrientation(const DeviceOrientation orientation) {
  ihs::log::debug("[camera_plugin] accelerometer: {}",
                  plugin_common_camera::DeviceOrientationName(orientation));
  if (orientation == device_orientation_) {
    return;
  }
  device_orientation_ = orientation;
  ihs::log::debug("[camera_plugin] device orientation: {}",
                  plugin_common_camera::DeviceOrientationName(orientation));
  device_channel_->InvokeMethod(
      "orientation_changed",
      std::make_unique<flutter::EncodableValue>(flutter::EncodableMap{
          {flutter::EncodableValue("orientation"),
           flutter::EncodableValue(
               plugin_common_camera::DeviceOrientationName(orientation))}}));
}

void CameraPlugin::availableCameras(
    const std::function<void(ErrorOr<flutter::EncodableList> reply)> result) {
  flutter::EncodableList list;
  for (const StillCameraInfo& camera : StillCameras::Get().List()) {
    const int64_t sensor_orientation =
        plugin_common_camera::SensorOrientation(camera.rotation);
    ihs::log::debug("[camera_plugin] camera {}: {}, sensor orientation {}",
                    camera.id, camera.lens_facing, sensor_orientation);
    list.emplace_back(flutter::EncodableMap{
        {flutter::EncodableValue("name"), flutter::EncodableValue(camera.id)},
        {flutter::EncodableValue("lensFacing"),
         flutter::EncodableValue(camera.lens_facing)},
        {flutter::EncodableValue("sensorOrientation"),
         flutter::EncodableValue(sensor_orientation)}});
  }
  result(ErrorOr(list));
}

void CameraPlugin::create(
    const flutter::EncodableMap& args,
    const std::function<void(ErrorOr<flutter::EncodableMap> reply)> result) {
  Encodable::PrintFlutterEncodableMap("create", args);
  const std::string camera_name = StringArg(args, "cameraName");
  const std::string resolution_preset = StringArg(args, "resolutionPreset");

  const auto info = StillCameras::Get().Find(camera_name);
  if (!info) {
    result(ErrorOr<flutter::EncodableMap>(
        FlutterError("camera_not_found", "No camera by this name.")));
    return;
  }
  // The accelerometer only for an app that uses a camera.
  WatchDeviceOrientation();
  std::string error;
  auto still = StillCamera::Open(camera_name, &error);
  if (!still) {
    result(ErrorOr<flutter::EncodableMap>(
        FlutterError("camera_access_denied", error)));
    return;
  }
  // The flash faces the way the back cameras do.
  std::optional<FlashLed> flash;
  if (info->lens_facing == "back") {
    flash = flash_;
  }
  g_cameras.emplace_back(std::make_shared<CameraContext>(
      *info, std::move(still), resolution_preset, std::move(flash)));

  auto map = flutter::EncodableMap();
  map[flutter::EncodableValue("cameraId")] =
      static_cast<int64_t>(g_cameras.size());
  result(ErrorOr(map));
}

void CameraPlugin::initialize(
    const flutter::EncodableMap& args,
    const std::function<void(ErrorOr<std::string> reply)> result) {
  const int32_t camera_id = IntArg(args, "cameraId");
  const std::string image_format_group = StringArg(args, "imageFormatGroup");
  const auto camera = FindCamera(camera_id);
  if (!camera) {
    result(ErrorOr<std::string>(
        FlutterError("camera_not_found", "No camera for this camera id.")));
    return;
  }
  const auto channel_name =
      camera->Initialize(registrar_, camera_id, image_format_group);
  result(ErrorOr(channel_name));
}

void CameraPlugin::takePicture(
    const flutter::EncodableMap& args,
    const std::function<void(ErrorOr<std::string> reply)> result) {
  const auto camera = FindCamera(IntArg(args, "cameraId"));
  if (!camera) {
    result(ErrorOr<std::string>(
        FlutterError("camera_not_found", "No camera for this camera id.")));
    return;
  }
  const bool async = CanPostToPlatformThread();
  // Without a way back to this thread, the outcome is waited for here.
  auto outcome = std::make_shared<CameraContext::PictureResult>();
  auto finish = [result](const CameraContext::PictureResult& picture) {
    if (picture.path) {
      result(ErrorOr(*picture.path));
    } else {
      result(
          ErrorOr<std::string>(FlutterError("capture_failed", picture.error)));
    }
  };
  std::string error;
  const bool started = camera->TakePicture(
      device_orientation_,
      [async, outcome, finish](CameraContext::PictureResult picture) {
        if (async) {
          Post([finish, picture = std::move(picture)] { finish(picture); });
        } else {
          *outcome = std::move(picture);
        }
      },
      &error);
  if (!started) {
    result(ErrorOr<std::string>(FlutterError("capture_already_active", error)));
    return;
  }
  if (!async) {
    camera->WaitForPicture();
    finish(*outcome);
  }
}

void CameraPlugin::startVideoRecording(
    const flutter::EncodableMap& /* args */,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  result(RecordingNotImplemented());
}

void CameraPlugin::pauseVideoRecording(
    const flutter::EncodableMap& /* args */,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  result(RecordingNotImplemented());
}

void CameraPlugin::resumeVideoRecording(
    const flutter::EncodableMap& /* args */,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  result(RecordingNotImplemented());
}

void CameraPlugin::stopVideoRecording(
    const flutter::EncodableMap& /* args */,
    const std::function<void(ErrorOr<std::string> reply)> result) {
  result(ErrorOr<std::string>(RecordingNotImplemented()));
}

void CameraPlugin::pausePreview(
    const flutter::EncodableMap& args,
    const std::function<void(ErrorOr<double> reply)> result) {
  // method arguments
  int32_t cameraId = 0;

  for (const auto& [fst, snd] : args) {
    if (auto key = std::get<std::string>(fst);
        key == "cameraId" && std::holds_alternative<int32_t>(snd)) {
      cameraId = std::get<int32_t>(snd);
    }
  }
  (void)cameraId;

  IHS_DEBUG("[camera_plugin] pausePreview: camera_id: {}", cameraId);
  result(ErrorOr<double>(1));
}

void CameraPlugin::resumePreview(
    const flutter::EncodableMap& args,
    const std::function<void(ErrorOr<double> reply)> result) {
  // method arguments
  int32_t cameraId = 0;

  for (const auto& [fst, snd] : args) {
    if (auto key = std::get<std::string>(fst);
        key == "cameraId" && std::holds_alternative<int32_t>(snd)) {
      cameraId = std::get<int32_t>(snd);
    }
  }

  IHS_DEBUG("[camera_plugin] resumePreview: camera_id: {}", cameraId);
  result(ErrorOr<double>(cameraId));
}

void CameraPlugin::lockCaptureOrientation(
    const flutter::EncodableMap& args,
    const std::function<void(ErrorOr<std::string>)> result) {
  const auto camera = FindCamera(IntArg(args, "cameraId"));
  if (!camera) {
    result(ErrorOr<std::string>(
        FlutterError("camera_not_found", "No camera for this camera id.")));
    return;
  }
  const std::string name = StringArg(args, "orientation");
  const auto orientation = plugin_common_camera::ParseDeviceOrientation(name);
  if (!orientation) {
    result(ErrorOr<std::string>(FlutterError(
        "invalid_orientation", "Not a device orientation: " + name)));
    return;
  }
  camera->LockCaptureOrientation(*orientation);
  result(ErrorOr(name));
}

void CameraPlugin::unlockCaptureOrientation(
    const flutter::EncodableMap& args,
    const std::function<void(ErrorOr<std::string>)> result) {
  const auto camera = FindCamera(IntArg(args, "cameraId"));
  if (!camera) {
    result(ErrorOr<std::string>(
        FlutterError("camera_not_found", "No camera for this camera id.")));
    return;
  }
  camera->UnlockCaptureOrientation();
  result(ErrorOr(std::string()));
}

void CameraPlugin::setFlashMode(
    const flutter::EncodableMap& args,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  const auto camera = FindCamera(IntArg(args, "cameraId"));
  if (!camera) {
    result(FlutterError("camera_not_found", "No camera for this camera id."));
    return;
  }
  const std::string name = StringArg(args, "mode");
  const auto mode = ParseFlashMode(name);
  if (!mode) {
    result(FlutterError("setFlashModeFailed", "Not a flash mode: " + name));
    return;
  }
  std::string error;
  if (!camera->SetFlashMode(*mode, &error)) {
    result(FlutterError("setFlashModeFailed", error));
    return;
  }
  result(std::nullopt);
}

void CameraPlugin::setFocusMode(
    const flutter::EncodableMap& args,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  // method arguments
  int32_t cameraId = 0;
  std::string mode;

  for (const auto& [fst, snd] : args) {
    if (auto key = std::get<std::string>(fst);
        key == "cameraId" && std::holds_alternative<int32_t>(snd)) {
      cameraId = std::get<int32_t>(snd);
    } else if (key == "mode" && std::holds_alternative<std::string>(snd)) {
      mode = std::get<std::string>(snd);
    }
  }
  (void)cameraId;
  (void)mode;
  IHS_DEBUG("[camera_plugin] setFocusMode: camera_id: {}, mode: {}", cameraId,
            mode);

  result(std::nullopt);
}

void CameraPlugin::setExposureMode(
    const flutter::EncodableMap& args,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  Encodable::PrintFlutterEncodableMap("setExposureMode", args);

  result(std::nullopt);
}

void CameraPlugin::setExposurePoint(
    const flutter::EncodableMap& args,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  Encodable::PrintFlutterEncodableMap("setExposurePoint", args);

  result(std::nullopt);
}

void CameraPlugin::setFocusPoint(
    const flutter::EncodableMap& args,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  Encodable::PrintFlutterEncodableMap("setFocusPoint", args);
  result(std::nullopt);
}

void CameraPlugin::setExposureOffset(
    const flutter::EncodableMap& args,
    const std::function<void(ErrorOr<double> reply)> result) {
  // method arguments
  int32_t cameraId = 0;
  double offset;

  for (const auto& [fst, snd] : args) {
    if (auto key = std::get<std::string>(fst);
        key == "cameraId" && std::holds_alternative<int32_t>(snd)) {
      cameraId = std::get<int32_t>(snd);
    } else if (key == "offset" && std::holds_alternative<double>(snd)) {
      offset = std::get<double>(snd);
    }
  }
  (void)cameraId;
  IHS_DEBUG("[camera_plugin] setExposureOffset: camera_id: {}, offset: {}",
            cameraId, offset);
  result(ErrorOr(offset));
}

void CameraPlugin::getExposureOffsetStepSize(
    const flutter::EncodableMap& args,
    const std::function<void(ErrorOr<double> reply)> result) {
  // method arguments
  int32_t cameraId = 0;

  for (const auto& [fst, snd] : args) {
    if (auto key = std::get<std::string>(fst);
        key == "cameraId" && std::holds_alternative<int32_t>(snd)) {
      cameraId = std::get<int32_t>(snd);
    }
  }
  (void)cameraId;
  IHS_DEBUG("[camera_plugin] getExposureOffsetStepSize: camera_id: {}",
            cameraId);

  result(ErrorOr<double>(2));
}

void CameraPlugin::getMinExposureOffset(
    const flutter::EncodableMap& args,
    const std::function<void(ErrorOr<double> reply)> result) {
  // method arguments
  int32_t cameraId = 0;

  for (const auto& [fst, snd] : args) {
    if (auto key = std::get<std::string>(fst);
        key == "cameraId" && std::holds_alternative<int32_t>(snd)) {
      cameraId = std::get<int32_t>(snd);
    }
  }
  (void)cameraId;
  IHS_DEBUG("[camera_plugin] getMinExposureOffset: camera_id: {}", cameraId);
  result(ErrorOr<double>(0));
}

void CameraPlugin::getMaxExposureOffset(
    const flutter::EncodableMap& args,
    const std::function<void(ErrorOr<double> reply)> result) {
  // method arguments
  int32_t cameraId = 0;

  for (const auto& [fst, snd] : args) {
    if (auto key = std::get<std::string>(fst);
        key == "cameraId" && std::holds_alternative<int32_t>(snd)) {
      cameraId = std::get<int32_t>(snd);
    }
  }
  (void)cameraId;
  IHS_DEBUG("[camera_plugin] getMaxExposureOffset: camera_id: {}", cameraId);
  result(ErrorOr<double>(64));
}

void CameraPlugin::getMaxZoomLevel(
    const flutter::EncodableMap& args,
    const std::function<void(ErrorOr<double> reply)> result) {
  // method arguments
  int32_t cameraId = 0;

  for (const auto& [fst, snd] : args) {
    if (auto key = std::get<std::string>(fst);
        key == "cameraId" && std::holds_alternative<int32_t>(snd)) {
      cameraId = std::get<int32_t>(snd);
    }
  }
  (void)cameraId;
  IHS_DEBUG("[camera_plugin] getMaxZoomLevel: camera_id: {}", cameraId);
  result(ErrorOr<double>(32));
}

void CameraPlugin::getMinZoomLevel(
    const flutter::EncodableMap& args,
    const std::function<void(ErrorOr<double> reply)> result) {
  // method arguments
  int32_t cameraId = 0;

  for (const auto& [fst, snd] : args) {
    if (auto key = std::get<std::string>(fst);
        key == "cameraId" && std::holds_alternative<int32_t>(snd)) {
      cameraId = std::get<int32_t>(snd);
    }
  }
  (void)cameraId;
  IHS_DEBUG("[camera_plugin] getMinZoomLevel: camera_id: {}", cameraId);

  result(ErrorOr<double>(0));
}

void CameraPlugin::dispose(
    const flutter::EncodableMap& args,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  // method arguments
  int32_t cameraId = 0;

  for (const auto& [fst, snd] : args) {
    if (auto key = std::get<std::string>(fst);
        key == "cameraId" && std::holds_alternative<int32_t>(snd)) {
      cameraId = std::get<int32_t>(snd);
    }
  }
  if (!FindCamera(cameraId)) {
    result(FlutterError("camera_not_found", "No camera for this camera id."));
    return;
  }
  // Empty the slot itself.  A copy of the pointer was reset here before, so
  // the camera, its texture and its hold on the device were never let go.
  g_cameras[static_cast<size_t>(cameraId) - 1].reset();
  IHS_DEBUG("[camera_plugin] dispose: {}", cameraId);
  result(std::nullopt);
}

}  // namespace camera_plugin