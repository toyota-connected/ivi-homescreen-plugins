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

#include "camera_host.h"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <system_error>
#include <utility>

#include <flutter/event_stream_handler_functions.h>
#include <flutter/method_call.h>
#include <flutter/method_result.h>
#include <flutter/standard_method_codec.h>
#include <ihs/platform_view.h>

#include "gl/gl_context.h"
#include "gl/shell_egl.h"
#include "glib/user_files.h"
#include "i420.h"
#include "logging/logging.h"
#include "time/time_tools.h"

namespace camera_plugin {

namespace {

// The plugins that can still take a task on the platform thread, by token.
std::mutex g_plugins_mutex;
std::map<uintptr_t, CameraHost*> g_plugins;
uintptr_t g_next_token = 1;

// Whether work can be handed back to this thread later.  It cannot with a
// shell that predates the call.
bool CanPostToPlatformThread() {
  return ihs_pv_post_platform_task != nullptr &&
         ihs_pv_is_platform_thread != nullptr &&
         ihs_pv_is_platform_thread() == 1;
}

}  // namespace

// Says so rather than let an app wait, or take it that a video was saved.
static FlutterError RecordingNotImplemented() {
  return FlutterError("not_implemented",
                      "Recording a video is not implemented.");
}

CameraHost::CameraHost(flutter::PluginRegistrar* registrar)
    : registrar_(registrar) {
  {
    const std::lock_guard lock(g_plugins_mutex);
    token_ = g_next_token++;
    g_plugins.emplace(token_, this);
  }

  auto messenger = registrar_->messenger();
  image_channel_ =
      std::make_unique<flutter::EventChannel<flutter::EncodableValue>>(
          messenger, "camera_linux/image_stream",
          &flutter::StandardMethodCodec::GetInstance());

  auto handler = std::make_unique<
      flutter::StreamHandlerFunctions<flutter::EncodableValue>>(
      /* on_listen */
      [this](
          const flutter::EncodableValue* args,
          std::unique_ptr<flutter::EventSink<flutter::EncodableValue>>&& sink)
          -> std::unique_ptr<
              flutter::StreamHandlerError<flutter::EncodableValue>> {
        ihs::log::info("[camera_plugin] image_stream on_listen");
        if (!CanPostToPlatformThread()) {
          // Frames come on the camera's thread, and the sink is not to be used
          // there.
          return std::make_unique<
              flutter::StreamHandlerError<flutter::EncodableValue>>(
              "not_supported",
              "This shell cannot run tasks on the platform thread.", nullptr);
        }
        const auto camera = ImageStreamCamera(args);
        if (camera && !FindView(*camera)) {
          return std::make_unique<
              flutter::StreamHandlerError<flutter::EncodableValue>>(
              "camera_not_found", "No camera for this camera id.", nullptr);
        }
        image_camera_ = camera.value_or(kAnyCamera);
        image_sink_ = std::move(sink);
        StartImageStream();
        return nullptr;
      },
      /* on_cancel */
      [this](const flutter::EncodableValue* /*args*/)
          -> std::unique_ptr<
              flutter::StreamHandlerError<flutter::EncodableValue>> {
        ihs::log::info("[camera_plugin] image_stream on_cancel");
        StopImageStream();
        image_sink_.reset();
        return nullptr;
      });

  image_channel_->SetStreamHandler(std::move(handler));

  // camera_linux says "start" before its first call.  After a hot restart
  // that is the new Dart code's: the cameras the old one made are not known
  // to anything any more, so they are disposed of.
  lifecycle_channel_ =
      std::make_unique<flutter::MethodChannel<flutter::EncodableValue>>(
          messenger, "camera_linux/lifecycle",
          &flutter::StandardMethodCodec::GetInstance());
  lifecycle_channel_->SetMethodCallHandler(
      [this](const flutter::MethodCall<flutter::EncodableValue>& call,
             std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>>
                 result) {
        if (call.method_name() != "start") {
          result->NotImplemented();
          return;
        }
        DisposeAll();
        result->Success();
        // The new Dart code has not been told.
        SendOrientation();
      });
}

void CameraHost::WatchOrientation(const CameraPlacement& placement) {
  if (placement.lens_direction == LensDirection::kExternal) {
    return;
  }
  if (placement.sensor_orientation % 180 != 0) {
    made_for_portrait_ = true;
  }
  if (orientation_watcher_) {
    return;
  }
  orientation_watcher_ =
      std::make_unique<plugin_common_camera::DeviceOrientationWatcher>(
          [this](const plugin_common_camera::DeviceOrientation held) {
            held_ = static_cast<int>(held);
            if (ihs_pv_post_platform_task != nullptr) {
              // NOLINTNEXTLINE(performance-no-int-to-ptr)
              ihs_pv_post_platform_task(&OnOrientationTask,
                                        reinterpret_cast<void*>(token_));
            }
          });
}

// static
void CameraHost::OnOrientationTask(void* user_data) {
  CameraHost* plugin = nullptr;
  {
    const std::lock_guard lock(g_plugins_mutex);
    const auto it = g_plugins.find(reinterpret_cast<uintptr_t>(user_data));
    if (it != g_plugins.end()) {
      plugin = it->second;
    }
  }
  // The plugin is destroyed on this thread, so it cannot go in between.
  if (plugin) {
    plugin->SendOrientation();
  }
}

void CameraHost::SendOrientation() {
  const int held = held_;
  if (held < 0) {
    return;
  }
  const char* name =
      plugin_common_camera::DeviceOrientationName(ReportedOrientation(
          made_for_portrait_,
          static_cast<plugin_common_camera::DeviceOrientation>(held)));
  ihs::log::debug("[camera_plugin] device orientation: {}", name);
  lifecycle_channel_->InvokeMethod(
      "deviceOrientation",
      std::make_unique<flutter::EncodableValue>(std::string(name)));
}

void CameraHost::DisposeAll() {
  std::vector<int64_t> texture_ids;
  texture_ids.reserve(views_.size());
  for (const auto& [texture_id, stream] : views_) {
    texture_ids.push_back(texture_id);
  }
  if (!texture_ids.empty()) {
    ihs::log::info("[camera_plugin] disposing of {} cameras left from before",
                   texture_ids.size());
  }
  for (const int64_t texture_id : texture_ids) {
    Dispose(texture_id);
  }
}

CameraHost::~CameraHost() {
  Close();
}

void CameraHost::Close() {
  {
    const std::lock_guard lock(g_plugins_mutex);
    g_plugins.erase(token_);
  }
  while (!image_streams_.empty()) {
    RemoveImageStream(image_streams_.begin()->first);
  }
  views_.clear();
  // As do the recordings, which are written to the end.
  while (!recordings_.empty()) {
    ForgetRecording(recordings_.begin()->first);
  }
  for (std::thread& thread : finishing_) {
    thread.join();
  }
  finishing_.clear();
  while (!captures_.empty()) {
    ForgetCapture(captures_.begin()->first);
  }
}

std::shared_ptr<CameraView> CameraHost::FindView(
    const int64_t texture_id) const {
  const auto it = views_.find(texture_id);
  return it == views_.end() ? nullptr : it->second;
}

void CameraHost::StopAll() {
  for (const auto& [id, stream] : views_) {
    stream->Stop();
  }
  // One that is beginning may be looking for its source of sound.
  for (auto& [id, entry] : recordings_) {
    if (entry.worker.joinable()) {
      entry.worker.join();
    }
  }
  for (std::thread& thread : finishing_) {
    thread.join();
  }
  finishing_.clear();
}

void CameraHost::OnChange(Change change) {
  {
    const std::lock_guard lock(changes_mutex_);
    changes_.push_back(std::move(change));
  }
  if (ihs_pv_post_platform_task != nullptr) {
    // The token is not a pointer, so a task the shell drops at shutdown, or
    // runs after this plugin is gone, costs nothing.
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    ihs_pv_post_platform_task(&OnPlatformTask, reinterpret_cast<void*>(token_));
  }
}

// static
void CameraHost::OnPlatformTask(void* user_data) {
  CameraHost* plugin = nullptr;
  {
    const std::lock_guard lock(g_plugins_mutex);
    const auto it = g_plugins.find(reinterpret_cast<uintptr_t>(user_data));
    if (it != g_plugins.end()) {
      plugin = it->second;
    }
  }
  // The plugin is destroyed on this thread, so it cannot go in between.
  if (plugin) {
    plugin->HandleChanges();
  }
}

void CameraHost::HandleChanges() {
  std::vector<Change> changes;
  {
    const std::lock_guard lock(changes_mutex_);
    changes.swap(changes_);
  }
  for (const auto& [texture_id, run, error] : changes) {
    const auto stream = FindView(texture_id);
    if (!stream || stream->run() != run) {
      continue;  // disposed of, or started again since
    }
    if (error) {
      stream->Stop();
    }
    const auto it = initializing_.find(texture_id);
    if (it == initializing_.end()) {
      if (error) {
        SendEnded(texture_id, *error);
      }
      continue;
    }
    const auto reply = std::move(it->second);
    initializing_.erase(it);
    if (error) {
      reply(ErrorOr<PlatformSize>(FlutterError(
          "initialize_failed", "The camera did not start: " + *error + ".")));
    } else {
      reply(ErrorOr(
          PlatformSize(stream->camera_width(), stream->camera_height())));
    }
  }
}

void CameraHost::SendError(const int64_t texture_id,
                           const std::string& description) const {
  flutter::MethodChannel<> channel(
      registrar_->messenger(),
      "plugins.flutter.io/camera_linux/camera" + std::to_string(texture_id),
      &flutter::StandardMethodCodec::GetInstance());
  channel.InvokeMethod(
      "error", std::make_unique<flutter::EncodableValue>(flutter::EncodableMap{
                   {flutter::EncodableValue("description"),
                    flutter::EncodableValue(description)}}));
}

void CameraHost::SendEnded(const int64_t texture_id,
                           const std::string& why) const {
  SendError(texture_id, "The camera stopped: " + why + ".");
  flutter::MethodChannel<> channel(
      registrar_->messenger(),
      "plugins.flutter.io/camera_linux/camera" + std::to_string(texture_id),
      &flutter::StandardMethodCodec::GetInstance());
  channel.InvokeMethod("camera_closing", nullptr);
}

ErrorOr<flutter::EncodableList> CameraHost::GetCameraDescriptions() {
  flutter::EncodableList list;
  for (const Camera& camera : ListCameras()) {
    WatchOrientation(camera.placement);
    const char* facing = LensDirectionName(camera.placement.lens_direction);
    ihs::log::debug("[camera_plugin] detected camera: {} ({}), {}, {}",
                    camera.name, camera.id, facing,
                    camera.placement.sensor_orientation);
    list.emplace_back(flutter::EncodableMap{
        {flutter::EncodableValue("name"), flutter::EncodableValue(camera.name)},
        {flutter::EncodableValue("lensDirection"),
         flutter::EncodableValue(std::string(facing))},
        {flutter::EncodableValue("sensorOrientation"),
         flutter::EncodableValue(camera.placement.sensor_orientation)},
    });
  }
  return ErrorOr<flutter::EncodableList>(std::move(list));
}

ErrorOr<flutter::EncodableList> CameraHost::GetAvailableCameras() {
  flutter::EncodableList list;
  for (const Camera& camera : ListCameras()) {
    list.emplace_back(std::in_place_type<std::string>, camera.name);
  }
  return ErrorOr<flutter::EncodableList>(std::move(list));
}

std::optional<CameraMode> CameraHost::ChooseMode(
    const std::string& camera_id,
    const PlatformMediaSettings& settings) {
  CameraWish wish;
  switch (settings.resolution_preset()) {
    case PlatformResolutionPreset::low:
      wish.size = CameraSize{320, 240};
      break;
    case PlatformResolutionPreset::medium:
      wish.size = CameraSize{640, 480};
      break;
    case PlatformResolutionPreset::high:
      wish.size = CameraSize{1280, 720};
      break;
    case PlatformResolutionPreset::veryHigh:
      wish.size = CameraSize{1920, 1080};
      break;
    case PlatformResolutionPreset::ultraHigh:
      wish.size = CameraSize{3840, 2160};
      break;
    case PlatformResolutionPreset::max:
      break;
  }
  if (const int64_t* fps = settings.frames_per_second();
      fps != nullptr && *fps > 0) {
    wish.fps = static_cast<double>(std::min<int64_t>(*fps, 1000));
  }
  if (const char* format = std::getenv("CAMERA_OUTPUT_FORMAT");
      format != nullptr && *format != '\0') {
    if (std::strcmp(format, "YUY2") == 0) {
      wish.format = CameraFormat::kYuy2;
    } else if (std::strcmp(format, "NV12") == 0) {
      wish.format = CameraFormat::kNv12;
    } else if (std::strcmp(format, "MJPEG") == 0) {
      wish.format = CameraFormat::kMjpeg;
    } else {
      ihs::log::error(
          "[camera_plugin] CAMERA_OUTPUT_FORMAT is {}: not YUY2, NV12 or "
          "MJPEG, so it is ignored",
          format);
    }
  }
  // The same in every context that shares the shell's, so a short-lived one.
  GLint limit = 0;
  {
    plugin_common::GlContext gl(registrar_->texture_registrar(),
                                plugin_common::ShellEglFromShell(),
                                "CAMERA_SHARED_CONTEXT");
    if (const plugin_common::GlContext::Scope context(gl); context.current()) {
      glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
    }
    gl.Destroy();
  }
  if (limit > 0) {
    wish.limit = static_cast<uint32_t>(limit);
  }

  const auto offers = Offers(camera_id);
  if (!offers) {
    // Not there, or no answer: initialize() finds out which.
    CameraMode mode;
    mode.format = wish.format.value_or(CameraFormat::kYuy2);
    return mode;
  }
  return ChooseCameraMode(*offers, wish);
}

void CameraHost::Create(
    const std::string& camera_id,
    const PlatformMediaSettings& settings,
    const std::function<void(ErrorOr<int64_t> reply)> result) {
  // One that is not there goes on as it is: initialize() reports it.
  const Camera camera = FindCameraNamed(camera_id).value_or(
      Camera{camera_id, camera_id, CameraPlacement{}});
  ihs::log::debug("[camera_plugin] create {}: {}", camera_id, camera.id);
  // Each create has a stream and texture of its own, even for a camera that
  // is open already, so disposing of one leaves the others showing.
  const auto mode = ChooseMode(camera.id, settings);
  if (!mode) {
    result(ErrorOr<int64_t>(
        FlutterError("unsupported_format",
                     "The camera offers no format that can be shown.")));
    return;
  }
  auto new_camera = MakeView(camera.id, *mode);
  auto listened = std::make_shared<Listened>();
  VideoOptions video;
  video.sound = settings.enable_audio();
  if (const int64_t* bitrate = settings.video_bitrate()) {
    video.video_bitrate = *bitrate;
  }
  if (const int64_t* bitrate = settings.audio_bitrate()) {
    video.sound_bitrate = *bitrate;
  }
  const auto wants_images = [this, texture_id = new_camera->texture_id(),
                             listened] {
    return listened->on || SharedStreamWants(texture_id);
  };
  new_camera->wants_image_frames = [wants_images, slot = video.slot] {
    if (wants_images()) {
      return true;
    }
    const std::lock_guard lock(slot->mutex);
    return slot->recording != nullptr;
  };

  new_camera->on_image_frame = [this, texture_id = new_camera->texture_id(),
                                listened, slot = video.slot](
                                   CameraView::I420Frame frame) {
    std::shared_ptr<CameraRecording> recording;
    {
      const std::lock_guard lock(slot->mutex);
      recording = slot->recording;
    }
    if (recording) {
      recording->AddPicture({frame.y.data(), frame.u.data(), frame.v.data(),
                             frame.y_stride, frame.u_stride, frame.v_stride},
                            frame.time);
    }
    const bool own = listened->on;
    const bool shared = SharedStreamWants(texture_id);
    if (!own && !shared) {
      return;
    }
    Image image;
    if (own) {
      image.format = listened->format;
      const I420Planes planes{frame.y.data(), frame.u.data(), frame.v.data(),
                              frame.y_stride, frame.u_stride, frame.v_stride};
      if (image.format == ImageFormat::kNv21) {
        image.packed = I420ToNv21(planes, frame.width, frame.height);
      } else if (image.format == ImageFormat::kBgra) {
        image.packed = I420ToBgra(planes, frame.width, frame.height);
      }
    }
    image.i420 = std::move(frame);
    OnImageFrame(texture_id, std::move(image));
  };

  if (new_camera->texture_id() < 0) {
    result(ErrorOr<int64_t>(FlutterError(
        "texture_failed", "Could not register the preview texture.")));
    return;
  }
  new_camera->on_change = [this, texture_id = new_camera->texture_id()](
                              const int run, const char* error) {
    OnChange({texture_id, run,
              error ? std::optional<std::string>(error) : std::nullopt});
  };
  const int64_t texture_id = new_camera->texture_id();
  views_.insert({texture_id, std::move(new_camera)});
  video_options_[texture_id] = std::move(video);
  Capture& capture = captures_[texture_id];
  capture.placement = camera.placement;
  if (capture.placement.lens_direction == LensDirection::kBack) {
    capture.flash = plugin_common_camera::FlashLed::Find();
  }
  WatchOrientation(capture.placement);
  AddImageStream(texture_id, std::move(listened));
  ihs::log::debug("[camera_plugin] camera_id {}'s texture_id: {}", camera_id,
                  texture_id);
  result(ErrorOr<int64_t>(texture_id));
}

void CameraHost::Initialize(
    const int64_t texture_id,
    const std::function<void(ErrorOr<PlatformSize> reply)> result) {
  const auto view = FindView(texture_id);
  if (!view) {
    result(ErrorOr<PlatformSize>(
        FlutterError("camera_not_found", "No camera for this texture id.")));
    return;
  }

  if (initializing_.find(texture_id) != initializing_.end()) {
    result(ErrorOr<PlatformSize>(FlutterError(
        "already_initializing", "The camera is being initialized already.")));
    return;
  }
  const PlatformSize size(view->camera_width(), view->camera_height());
  if (view->showing()) {
    result(ErrorOr(size));
    return;
  }

  ihs::log::debug("[camera_plugin] start the stream for camera_id: {}",
                  view->camera_id());
  const bool connected = Connect();
  if (connected) {
    // The camera chooses its exposure and focus, as the app is told.
    if (CameraControls* controls = Controls(*view)) {
      controls->Reset();
    }
  }
  if (!connected || !view->Start()) {
    result(ErrorOr<PlatformSize>(
        FlutterError("initialize_failed", "Could not start the camera.")));
    return;
  }
  if (!CanPostToPlatformThread()) {
    // Nothing can bring the outcome back here, so it is only logged.
    result(ErrorOr(size));
    return;
  }
  initializing_.emplace(texture_id, result);
}

std::optional<FlutterError> CameraHost::Dispose(const int64_t texture_id) {
  ihs::log::debug("[camera_plugin] dispose texture_id: {}", texture_id);
  const auto stream = FindView(texture_id);
  if (!stream) {
    return FlutterError("camera_not_found", "No camera for this texture id.");
  }
  stream->Stop();
  if (const auto it = initializing_.find(texture_id);
      it != initializing_.end()) {
    const auto reply = std::move(it->second);
    initializing_.erase(it);
    reply(ErrorOr<PlatformSize>(
        FlutterError("disposed", "The camera was disposed of.")));
  }
  ForgetRecording(texture_id);
  video_options_.erase(texture_id);
  RemoveImageStream(texture_id);
  ForgetCapture(texture_id);
  // Forget the stream, which gives its texture back.
  views_.erase(texture_id);
  return {};
}

void CameraHost::TakePicture(
    const int64_t texture_id,
    const std::function<void(ErrorOr<std::string> reply)> result) {
  ihs::log::debug("[camera_plugin] take picture for texture_id: {}",
                  texture_id);
  const auto stream = FindView(texture_id);
  if (!stream) {
    result(ErrorOr<std::string>(
        FlutterError("camera_not_found", "No camera for this texture id.")));
    return;
  }
  if (stream->taking_picture()) {
    result(ErrorOr<std::string>(FlutterError(
        "capture_in_progress", "A picture is being taken already.")));
    return;
  }
  const Capture& capture = captures_[texture_id];
  const int rotation = TurnFor(capture);
  using Flash = CameraView::Flash;
  Flash flash = Flash::kOff;
  if (capture.flash && *capture.flash_mode == FlashMode::kAuto) {
    flash = Flash::kAuto;
  } else if (capture.flash && *capture.flash_mode == FlashMode::kAlways) {
    flash = Flash::kAlways;
  }
  if (stream->showing() && (flash != Flash::kOff || !stream->exposed())) {
    if (CanPostToPlatformThread()) {
      stream->takeSettledPicture(
          flash, rotation,
          [led = capture.flash, now = capture.flash_mode](const bool on) {
            // Off after the picture, unless the torch was set meanwhile.
            if (led) {
              led->Set(on || *now == FlashMode::kTorch);
            }
          },
          [this, result](std::optional<std::string> path) {
            {
              const std::lock_guard lock(pictures_mutex_);
              pictures_.push_back({std::move(path), result});
            }
            // NOLINTNEXTLINE(performance-no-int-to-ptr)
            ihs_pv_post_platform_task(&OnPictureTask,
                                      reinterpret_cast<void*>(token_));
          });
      return;
    }
    ihs::log::warn(
        "[camera_plugin] this shell cannot bring a later picture back: taken "
        "at once, without the flash.");
  }
  Reply({stream->takePicture(rotation), result});
}

// static
void CameraHost::Reply(Picture picture) {
  if (!picture.path) {
    picture.reply(ErrorOr<std::string>(
        FlutterError("capture_failed", "Could not save the picture.")));
    return;
  }
  picture.reply(ErrorOr(std::move(*picture.path)));
}

// static
void CameraHost::OnPictureTask(void* user_data) {
  CameraHost* plugin = nullptr;
  {
    const std::lock_guard lock(g_plugins_mutex);
    const auto it = g_plugins.find(reinterpret_cast<uintptr_t>(user_data));
    if (it != g_plugins.end()) {
      plugin = it->second;
    }
  }
  // The plugin is destroyed on this thread, so it cannot go in between.
  if (plugin) {
    plugin->ReplyPictures();
  }
}

void CameraHost::ReplyPictures() {
  std::vector<Picture> pictures;
  {
    const std::lock_guard lock(pictures_mutex_);
    pictures.swap(pictures_);
  }
  for (Picture& picture : pictures) {
    Reply(std::move(picture));
  }
}

int CameraHost::TurnFor(const Capture& capture) const {
  const int held = held_;
  return PictureTurn(
      capture.placement, capture.locked,
      held < 0
          ? std::nullopt
          : std::optional(
                static_cast<plugin_common_camera::DeviceOrientation>(held)));
}

void CameraHost::ForgetCapture(const int64_t texture_id) {
  const auto it = captures_.find(texture_id);
  if (it == captures_.end()) {
    return;
  }
  if (it->second.flash && *it->second.flash_mode == FlashMode::kTorch) {
    it->second.flash->Set(false);
  }
  captures_.erase(it);
}

std::optional<FlutterError> CameraHost::LockCaptureOrientation(
    const int64_t texture_id,
    const std::string& orientation) {
  const auto it = captures_.find(texture_id);
  if (it == captures_.end()) {
    return FlutterError("camera_not_found", "No camera for this texture id.");
  }
  const auto parsed = plugin_common_camera::ParseDeviceOrientation(orientation);
  if (!parsed) {
    return FlutterError("invalid_orientation",
                        "Not a device orientation: " + orientation);
  }
  it->second.locked = parsed;
  return std::nullopt;
}

std::optional<FlutterError> CameraHost::UnlockCaptureOrientation(
    const int64_t texture_id) {
  const auto it = captures_.find(texture_id);
  if (it == captures_.end()) {
    return FlutterError("camera_not_found", "No camera for this texture id.");
  }
  it->second.locked.reset();
  return std::nullopt;
}

std::optional<FlutterError> CameraHost::SetFlashMode(const int64_t texture_id,
                                                     const std::string& mode) {
  const auto it = captures_.find(texture_id);
  if (it == captures_.end()) {
    return FlutterError("camera_not_found", "No camera for this texture id.");
  }
  FlashMode parsed = FlashMode::kOff;
  if (mode == "auto") {
    parsed = FlashMode::kAuto;
  } else if (mode == "always") {
    parsed = FlashMode::kAlways;
  } else if (mode == "torch") {
    parsed = FlashMode::kTorch;
  } else if (mode != "off") {
    return FlutterError("FLASH_ERROR", "Not a flash mode: " + mode);
  }
  Capture& capture = it->second;
  if (!capture.flash) {
    if (parsed == FlashMode::kOff) {
      return std::nullopt;
    }
    return FlutterError("FLASH_ERROR", "This camera has no flash.");
  }
  if (!capture.flash->Set(parsed == FlashMode::kTorch)) {
    return FlutterError("FLASH_ERROR", "The flash LED could not be set.");
  }
  *capture.flash_mode = parsed;
  return std::nullopt;
}

CameraHost::Recording* CameraHost::FindRecording(const int64_t texture_id) {
  const auto it = recordings_.find(texture_id);
  return it == recordings_.end() ? nullptr : &it->second;
}

void CameraHost::StartVideoRecording(
    const int64_t texture_id,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  const auto stream = FindView(texture_id);
  if (!stream) {
    result(FlutterError("camera_not_found", "No camera for this texture id."));
    return;
  }
  if (!VideoRecorder::Available() || !CanPostToPlatformThread()) {
    result(RecordingNotImplemented());
    return;
  }
  if (FindRecording(texture_id) != nullptr) {
    result(FlutterError("recording_in_progress",
                        "A video is being recorded already."));
    return;
  }
  if (!stream->showing()) {
    result(FlutterError("recording_failed", "The camera is not running."));
    return;
  }
  const VideoOptions& options = video_options_[texture_id];
  const auto directory =
      plugin_common_glib::UserDirectory(G_USER_DIRECTORY_VIDEOS);
  std::error_code error;
  const auto file = plugin_common_glib::CreateUserFile(
      directory,
      "VideoCapture_" + plugin_common::TimeTools::GetCurrentTimeString(), "mp4",
      error);
  if (!file) {
    result(FlutterError("recording_failed", "Cannot create a file in " +
                                                directory.string() + ": " +
                                                error.message()));
    return;
  }
  VideoRecorder::Settings settings;
  settings.path = file->path().string();
  settings.width = stream->camera_width();
  settings.height = stream->camera_height();
  if (stream->rate() > 0) {
    settings.fps = stream->rate();
  }
  // As the device is held now: a file has one turn.
  settings.rotation = TurnFor(captures_[texture_id]);
  settings.sound = options.sound;
  settings.video_bitrate = options.video_bitrate;
  settings.sound_bitrate = options.sound_bitrate;
  settings.on_stopped = [this, texture_id](const std::string& why) {
    Post([this, texture_id, why] {
      if (FindRecording(texture_id) != nullptr) {
        SendError(texture_id, "The recording stopped: " + why + ".");
      }
    });
  };

  const auto recording = std::make_shared<CameraRecording>(
      std::move(settings), options.sound ? MakeSound() : nullptr);
  Recording& entry = recordings_[texture_id];
  entry.recording = recording;
  entry.worker = std::thread([this, texture_id, recording, result] {
    auto why = recording->Begin();
    Post([this, texture_id, recording, result, why = std::move(why)] {
      Recording* now = FindRecording(texture_id);
      if (now == nullptr || now->recording != recording) {
        result(FlutterError("disposed", "The camera was disposed of."));
        return;
      }
      if (now->worker.joinable()) {
        now->worker.join();
      }
      now->busy = false;
      if (why) {
        recordings_.erase(texture_id);
        result(FlutterError("recording_failed",
                            "Could not start recording: " + *why + "."));
        return;
      }
      const auto& slot = video_options_[texture_id].slot;
      {
        const std::lock_guard lock(slot->mutex);
        slot->recording = recording;
      }
      result(std::nullopt);
    });
  });
}

void CameraHost::StopVideoRecording(
    const int64_t texture_id,
    const std::function<void(ErrorOr<std::string> reply)> result) {
  Recording* entry = FindRecording(texture_id);
  if (entry == nullptr || entry->busy) {
    result(ErrorOr<std::string>(
        FlutterError("not_recording", "No video is being recorded.")));
    return;
  }
  const auto& slot = video_options_[texture_id].slot;
  {
    const std::lock_guard lock(slot->mutex);
    slot->recording.reset();
  }
  entry->busy = true;
  entry->worker = std::thread([this, texture_id, recording = entry->recording,
                               result] {
    auto why = recording->Finish();
    Post([this, texture_id, recording, result, why = std::move(why)] {
      if (Recording* now = FindRecording(texture_id);
          now != nullptr && now->recording == recording) {
        if (now->worker.joinable()) {
          now->worker.join();
        }
        recordings_.erase(texture_id);
      }
      if (why) {
        result(ErrorOr<std::string>(FlutterError(
            "recording_failed", "Could not save the video: " + *why + ".")));
        return;
      }
      ihs::log::debug("[camera_plugin] video saved to {}", recording->path());
      result(ErrorOr<std::string>(recording->path()));
    });
  });
}

std::optional<FlutterError> CameraHost::PauseVideoRecording(
    const int64_t texture_id) {
  const Recording* entry = FindRecording(texture_id);
  if (entry == nullptr || entry->busy) {
    return FlutterError("not_recording", "No video is being recorded.");
  }
  entry->recording->Pause();
  return std::nullopt;
}

std::optional<FlutterError> CameraHost::ResumeVideoRecording(
    const int64_t texture_id) {
  const Recording* entry = FindRecording(texture_id);
  if (entry == nullptr || entry->busy) {
    return FlutterError("not_recording", "No video is being recorded.");
  }
  entry->recording->Resume();
  return std::nullopt;
}

void CameraHost::ForgetRecording(const int64_t texture_id) {
  const auto it = recordings_.find(texture_id);
  if (it == recordings_.end()) {
    return;
  }
  if (const auto options = video_options_.find(texture_id);
      options != video_options_.end()) {
    const std::lock_guard lock(options->second.slot->mutex);
    options->second.slot->recording.reset();
  }
  // Not on this thread: writing the file takes a moment.
  finishing_.emplace_back([recording = it->second.recording,
                           worker = std::move(it->second.worker),
                           running = !it->second.busy]() mutable {
    if (worker.joinable()) {
      worker.join();
    }
    // Does nothing where the worker finished it.
    if (const auto why = recording->Finish(); why && running) {
      ihs::log::error("[camera_plugin] the video was not saved: {}", *why);
    }
  });
  recordings_.erase(it);
}

void CameraHost::Post(std::function<void()> task) {
  {
    const std::lock_guard lock(tasks_mutex_);
    tasks_.push_back(std::move(task));
  }
  // NOLINTNEXTLINE(performance-no-int-to-ptr)
  ihs_pv_post_platform_task(&OnTask, reinterpret_cast<void*>(token_));
}

// static
void CameraHost::OnTask(void* user_data) {
  CameraHost* plugin = nullptr;
  {
    const std::lock_guard lock(g_plugins_mutex);
    const auto it = g_plugins.find(reinterpret_cast<uintptr_t>(user_data));
    if (it != g_plugins.end()) {
      plugin = it->second;
    }
  }
  // The plugin is destroyed on this thread, so it cannot go in between.
  if (!plugin) {
    return;
  }
  std::vector<std::function<void()>> tasks;
  {
    const std::lock_guard lock(plugin->tasks_mutex_);
    tasks.swap(plugin->tasks_);
  }
  for (const auto& task : tasks) {
    task();
  }
}

namespace {

FlutterError NoCamera() {
  return FlutterError("camera_not_found", "No camera for this texture id.");
}

}  // namespace

ErrorOr<double> CameraHost::GetMinZoomLevel(const int64_t texture_id) {
  if (!FindView(texture_id)) {
    return ErrorOr<double>(NoCamera());
  }
  return ErrorOr<double>(1.0);
}

ErrorOr<double> CameraHost::GetMaxZoomLevel(const int64_t texture_id) {
  const auto view = FindView(texture_id);
  if (!view) {
    return ErrorOr<double>(NoCamera());
  }
  CameraControls* controls = Controls(*view);
  return ErrorOr<double>(controls != nullptr ? controls->MaxZoom() : 1.0);
}

std::optional<FlutterError> CameraHost::SetZoomLevel(const int64_t texture_id,
                                                     const double zoom) {
  const auto view = FindView(texture_id);
  if (!view) {
    return NoCamera();
  }
  CameraControls* controls = Controls(*view);
  const double max = controls != nullptr ? controls->MaxZoom() : 1.0;
  // A little over, as the level is a double the app may have worked out.
  if (!(zoom >= 1.0 - 1e-6 && zoom <= max + 1e-6)) {
    return FlutterError(
        "ZOOM_ERROR",
        fmt::format("Zoom level {} is not from 1 to {}.", zoom, max));
  }
  if (controls != nullptr) {
    if (const char* why = controls->SetZoom(std::clamp(zoom, 1.0, max))) {
      return FlutterError("ZOOM_ERROR", why);
    }
  }
  return std::nullopt;
}

std::optional<FlutterError> CameraHost::SetExposureLocked(
    const int64_t texture_id,
    const bool locked) {
  const auto view = FindView(texture_id);
  if (!view) {
    return NoCamera();
  }
  CameraControls* controls = Controls(*view);
  const char* why = controls != nullptr ? controls->LockExposure(locked)
                    : locked ? "This camera's exposure cannot be locked."
                             : nullptr;
  if (why != nullptr) {
    return FlutterError("EXPOSURE_ERROR", why);
  }
  return std::nullopt;
}

ErrorOr<double> CameraHost::MaxOffset(const int64_t texture_id) {
  const auto view = FindView(texture_id);
  if (!view) {
    return ErrorOr<double>(NoCamera());
  }
  CameraControls* controls = Controls(*view);
  return ErrorOr<double>(controls != nullptr && controls->TakesOffsets()
                             ? kMaxExposureOffset
                             : 0.0);
}

ErrorOr<double> CameraHost::GetMinExposureOffset(const int64_t texture_id) {
  ErrorOr<double> max = MaxOffset(texture_id);
  if (max.has_error() || max.value() == 0.0) {
    return max;
  }
  return ErrorOr<double>(-max.value());
}

ErrorOr<double> CameraHost::GetMaxExposureOffset(const int64_t texture_id) {
  return MaxOffset(texture_id);
}

ErrorOr<double> CameraHost::GetExposureOffsetStepSize(
    const int64_t texture_id) {
  ErrorOr<double> max = MaxOffset(texture_id);
  if (max.has_error() || max.value() == 0.0) {
    return max;
  }
  return ErrorOr<double>(kExposureOffsetStep);
}

ErrorOr<double> CameraHost::SetExposureOffset(const int64_t texture_id,
                                              const double offset) {
  ErrorOr<double> max = MaxOffset(texture_id);
  if (max.has_error()) {
    return max;
  }
  // A little over, as the offset is a double the app may have worked out.
  if (!(std::abs(offset) <= max.value() + 1e-6)) {
    return ErrorOr<double>(
        FlutterError("EXPOSURE_OFFSET_ERROR",
                     fmt::format("Exposure offset {} is not from {} to {}.",
                                 offset, -max.value(), max.value())));
  }
  if (max.value() == 0.0) {
    return ErrorOr<double>(0.0);
  }
  const double rounded = RoundExposureOffset(offset);
  if (const char* why = Controls(*FindView(texture_id))->SetOffset(rounded)) {
    return ErrorOr<double>(FlutterError("EXPOSURE_OFFSET_ERROR", why));
  }
  return ErrorOr<double>(rounded);
}

std::optional<FlutterError> CameraHost::SetFocusLocked(const int64_t texture_id,
                                                       const bool locked) {
  const auto view = FindView(texture_id);
  if (!view) {
    return NoCamera();
  }
  if (CameraControls* controls = Controls(*view)) {
    if (const char* why = controls->LockFocus(locked)) {
      return FlutterError("FOCUS_ERROR", why);
    }
  }
  return std::nullopt;
}

void CameraHost::PausePreview(
    const int64_t texture_id,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  ihs::log::debug("[camera_plugin] pause preview texture_id: {}", texture_id);
  const auto view = FindView(texture_id);
  if (!view) {
    result(FlutterError("camera_not_found", "No camera for this texture id."));
    return;
  }
  view->PauseStream();
  result({});
}

void CameraHost::ResumePreview(
    const int64_t texture_id,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  ihs::log::debug("[camera_plugin] resume preview");
  const auto view = FindView(texture_id);
  if (!view) {
    result(FlutterError("camera_not_found", "No camera for this texture id."));
    return;
  }
  view->ResumeStream();
  result({});
}

// static
CameraHost::ImageFormat CameraHost::FormatWanted(
    const flutter::EncodableValue* args) {
  const auto* map = args ? std::get_if<flutter::EncodableMap>(args) : nullptr;
  if (!map) {
    return ImageFormat::kI420;
  }
  const auto it = map->find(flutter::EncodableValue("imageFormat"));
  const auto* name =
      it == map->end() ? nullptr : std::get_if<std::string>(&it->second);
  if (name && *name == "nv21") {
    return ImageFormat::kNv21;
  }
  if (name && *name == "bgra8888") {
    return ImageFormat::kBgra;
  }
  return ImageFormat::kI420;
}

void CameraHost::AddImageStream(const int64_t texture_id,
                                std::shared_ptr<Listened> listened) {
  auto& stream = image_streams_[texture_id];
  stream.listened = std::move(listened);
  stream.channel =
      std::make_unique<flutter::EventChannel<flutter::EncodableValue>>(
          registrar_->messenger(),
          "camera_linux/image_stream/" + std::to_string(texture_id),
          &flutter::StandardMethodCodec::GetInstance());
  stream.channel->SetStreamHandler(
      std::make_unique<
          flutter::StreamHandlerFunctions<flutter::EncodableValue>>(
          /* on_listen */
          [this, texture_id](
              const flutter::EncodableValue* args,
              std::unique_ptr<flutter::EventSink<flutter::EncodableValue>>&&
                  sink)
              -> std::unique_ptr<
                  flutter::StreamHandlerError<flutter::EncodableValue>> {
            if (!CanPostToPlatformThread()) {
              return std::make_unique<
                  flutter::StreamHandlerError<flutter::EncodableValue>>(
                  "not_supported",
                  "This shell cannot run tasks on the platform thread.",
                  nullptr);
            }
            const auto it = image_streams_.find(texture_id);
            if (it == image_streams_.end()) {
              return std::make_unique<
                  flutter::StreamHandlerError<flutter::EncodableValue>>(
                  "camera_not_found", "No camera for this camera id.", nullptr);
            }
            it->second.sink = std::move(sink);
            it->second.listened->format = FormatWanted(args);
            it->second.listened->on = true;
            return nullptr;
          },
          /* on_cancel */
          [this, texture_id](const flutter::EncodableValue* /*args*/)
              -> std::unique_ptr<
                  flutter::StreamHandlerError<flutter::EncodableValue>> {
            if (const auto it = image_streams_.find(texture_id);
                it != image_streams_.end()) {
              it->second.listened->on = false;
              it->second.sink.reset();
            }
            return nullptr;
          }));
}

void CameraHost::RemoveImageStream(const int64_t texture_id) {
  const auto it = image_streams_.find(texture_id);
  if (it == image_streams_.end()) {
    return;
  }
  it->second.listened->on = false;
  if (it->second.sink) {
    it->second.sink->EndOfStream();
  }
  // Takes the handler off the messenger.
  it->second.channel->SetStreamHandler(nullptr);
  image_streams_.erase(it);
}

void CameraHost::StartImageStream() {
  image_stream_active_ = true;
}

void CameraHost::StopImageStream() {
  image_stream_active_ = false;
}

// static
std::optional<int64_t> CameraHost::ImageStreamCamera(
    const flutter::EncodableValue* args) {
  const auto* map = args ? std::get_if<flutter::EncodableMap>(args) : nullptr;
  if (!map) {
    return std::nullopt;
  }
  const auto it = map->find(flutter::EncodableValue("cameraId"));
  if (it == map->end()) {
    return std::nullopt;
  }
  // Dart sends an int as 32 bits when it fits.
  if (const auto* id = std::get_if<int32_t>(&it->second)) {
    return *id;
  }
  if (const auto* id = std::get_if<int64_t>(&it->second)) {
    return *id;
  }
  return std::nullopt;
}

bool CameraHost::SharedStreamWants(const int64_t texture_id) const {
  if (!image_stream_active_) {
    return false;
  }
  const int64_t camera = image_camera_;
  return camera == kAnyCamera || camera == texture_id;
}

void CameraHost::OnImageFrame(const int64_t texture_id, Image image) {
  if (ihs_pv_post_platform_task == nullptr) {
    return;
  }
  bool post = false;
  {
    const std::lock_guard lock(image_mutex_);
    post = pending_images_.empty();
    pending_images_.insert_or_assign(texture_id, std::move(image));
  }
  if (post) {
    // As in OnChange: the token is not a pointer.
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    ihs_pv_post_platform_task(&OnImageTask, reinterpret_cast<void*>(token_));
  }
}

// static
void CameraHost::OnImageTask(void* user_data) {
  CameraHost* plugin = nullptr;
  {
    const std::lock_guard lock(g_plugins_mutex);
    const auto it = g_plugins.find(reinterpret_cast<uintptr_t>(user_data));
    if (it != g_plugins.end()) {
      plugin = it->second;
    }
  }
  // The plugin is destroyed on this thread, so it cannot go in between.
  if (plugin) {
    plugin->SendPendingImages();
  }
}

void CameraHost::SendPendingImages() {
  std::map<int64_t, Image> pending;
  {
    const std::lock_guard lock(image_mutex_);
    pending.swap(pending_images_);
  }
  for (auto& [texture_id, image] : pending) {
    // Not from a camera disposed of since.
    if (!FindView(texture_id)) {
      continue;
    }
    // Its own stream, and the shared one if that is listened to for it.  The
    // listens may have ended since the frame was kept.
    flutter::EventSink<flutter::EncodableValue>* own = nullptr;
    if (const auto it = image_streams_.find(texture_id);
        it != image_streams_.end() && it->second.listened->on &&
        // Listened to again since, for another format.
        it->second.listened->format == image.format) {
      own = it->second.sink.get();
    }
    flutter::EventSink<flutter::EncodableValue>* shared =
        SharedStreamWants(texture_id) ? image_sink_.get() : nullptr;
    if (own && image.format != ImageFormat::kI420) {
      own->Success(EncodePacked(image));
      own = nullptr;
    }
    if (!own && !shared) {
      continue;
    }
    const auto event = EncodeI420Frame(std::move(image.i420));
    if (own) {
      own->Success(event);
    }
    if (shared) {
      shared->Success(event);
    }
  }
}

// static
flutter::EncodableValue CameraHost::EncodePacked(Image& image) {
  using flutter::EncodableList;
  using flutter::EncodableMap;
  using flutter::EncodableValue;
  const bool bgra = image.format == ImageFormat::kBgra;
  const int32_t pixel = bgra ? 4 : 1;
  // As Android gives NV21: in one plane, with the rows of its Y.
  EncodableList planes;
  planes.emplace_back(EncodableMap{
      {EncodableValue("bytes"), EncodableValue(std::move(image.packed))},
      {EncodableValue("bytesPerRow"),
       EncodableValue(static_cast<int32_t>(image.i420.width) * pixel)},
      {EncodableValue("bytesPerPixel"), EncodableValue(pixel)},
  });
  return EncodableValue(EncodableMap{
      {EncodableValue("width"),
       EncodableValue(static_cast<int32_t>(image.i420.width))},
      {EncodableValue("height"),
       EncodableValue(static_cast<int32_t>(image.i420.height))},
      {EncodableValue("formatGroup"),
       EncodableValue(bgra ? "bgra8888" : "nv21")},
      {EncodableValue("raw"), EncodableValue(bgra ? "BGRA" : "NV21")},
      {EncodableValue("planes"), EncodableValue(std::move(planes))},
  });
}

// static
flutter::EncodableValue CameraHost::EncodeI420Frame(
    CameraView::I420Frame frame) {
  using flutter::EncodableList;
  using flutter::EncodableMap;
  using flutter::EncodableValue;

  const int width = frame.width;
  const int height = frame.height;
  const int y_stride = frame.y_stride;
  const int u_stride = frame.u_stride;
  const int v_stride = frame.v_stride;
  auto yv = std::move(frame.y);
  auto uvv = std::move(frame.u);
  auto vv = std::move(frame.v);

  // EncodableValue number arm often expects 32- or 64-bit; use int32_t here.
  const auto w32 = static_cast<std::int32_t>(width);
  const auto h32 = static_cast<std::int32_t>(height);
  const auto ys32 = static_cast<std::int32_t>(y_stride);
  const auto us32 = static_cast<std::int32_t>(u_stride);
  const auto vs32 = static_cast<std::int32_t>(v_stride);
  constexpr std::int32_t kBytesPerPixel = 1;

  EncodableList planes;

  // Plane 0 (Y)
  {
    EncodableMap m;
    m.emplace(EncodableValue(std::in_place_type<std::string>, "bytes"),
              EncodableValue(std::in_place_type<std::vector<std::uint8_t>>,
                             std::move(yv)));
    m.emplace(EncodableValue(std::in_place_type<std::string>, "bytesPerRow"),
              EncodableValue(std::in_place_type<std::int32_t>, ys32));
    m.emplace(EncodableValue(std::in_place_type<std::string>, "bytesPerPixel"),
              EncodableValue(std::in_place_type<std::int32_t>, kBytesPerPixel));
    planes.emplace_back(std::in_place_type<EncodableMap>, std::move(m));
  }

  // Plane 1 (U)
  {
    EncodableMap m;
    m.emplace(EncodableValue(std::in_place_type<std::string>, "bytes"),
              EncodableValue(std::in_place_type<std::vector<std::uint8_t>>,
                             std::move(uvv)));
    m.emplace(EncodableValue(std::in_place_type<std::string>, "bytesPerRow"),
              EncodableValue(std::in_place_type<std::int32_t>, us32));
    m.emplace(EncodableValue(std::in_place_type<std::string>, "bytesPerPixel"),
              EncodableValue(std::in_place_type<std::int32_t>, kBytesPerPixel));
    planes.emplace_back(std::in_place_type<EncodableMap>, std::move(m));
  }

  // Plane 2 (V)
  {
    EncodableMap m;
    m.emplace(EncodableValue(std::in_place_type<std::string>, "bytes"),
              EncodableValue(std::in_place_type<std::vector<std::uint8_t>>,
                             std::move(vv)));
    m.emplace(EncodableValue(std::in_place_type<std::string>, "bytesPerRow"),
              EncodableValue(std::in_place_type<std::int32_t>, vs32));
    m.emplace(EncodableValue(std::in_place_type<std::string>, "bytesPerPixel"),
              EncodableValue(std::in_place_type<std::int32_t>, kBytesPerPixel));
    planes.emplace_back(std::in_place_type<EncodableMap>, std::move(m));
  }

  EncodableMap event;
  event.emplace(EncodableValue(std::in_place_type<std::string>, "width"),
                EncodableValue(std::in_place_type<std::int32_t>, w32));
  event.emplace(EncodableValue(std::in_place_type<std::string>, "height"),
                EncodableValue(std::in_place_type<std::int32_t>, h32));
  event.emplace(EncodableValue(std::in_place_type<std::string>, "formatGroup"),
                EncodableValue(std::in_place_type<std::string>, "yuv420"));
  event.emplace(EncodableValue(std::in_place_type<std::string>, "raw"),
                EncodableValue(std::in_place_type<std::string>, "I420"));
  event.emplace(
      EncodableValue(std::in_place_type<std::string>, "planes"),
      EncodableValue(std::in_place_type<EncodableList>, std::move(planes)));

  EncodableValue encoded(std::in_place_type<EncodableMap>, std::move(event));
  return encoded;
}

}  // namespace camera_plugin
