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

#include "camera_plugin.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <fmt/format.h>
#include <glib-2.0/glib.h>
#include <ihs/platform_view.h>
#include <jpeglib.h>

#include <flutter/event_stream_handler_functions.h>
#include <flutter/method_channel.h>
#include <flutter/plugin_registrar_homescreen.h>
#include <flutter/standard_method_codec.h>

#include "camera_controls.h"
#include "camera_names.h"
#include "gl/shell_egl.h"
#include "glib/user_files.h"
#include "pipewire_graph.h"
#include "plugins/common/common.h"

#include <pipewire/pipewire.h>

struct CameraInfo {
  uint32_t id;
  std::string name;
};

// Global vector to store camera info
std::vector<CameraInfo> cameras;

// Callback function for detecting cameras
void on_global(void* /*data*/,
               uint32_t id,
               uint32_t /*permissions*/,
               const char* /*type*/,
               uint32_t /*version*/,
               const struct spa_dict* props) {
  if (!props)
    return;

  const char* media_class = spa_dict_lookup(props, "media.class");
  const char* name = spa_dict_lookup(props, "node.description");

  if (media_class && std::string(media_class) == "Video/Source") {
    ihs::log::debug("found camera: {} (id: {})", name, id);
    cameras.push_back({id, name ? name : "Unknown"});
  }
}

using namespace plugin_common;

namespace camera_plugin {

namespace {

// The plugins that can still take a task on the platform thread, by token.
std::mutex g_plugins_mutex;
std::map<uintptr_t, CameraPlugin*> g_plugins;
uintptr_t g_next_token = 1;

// Whether work can be handed back to this thread later.  It cannot with a
// shell that predates the call.
bool CanPostToPlatformThread() {
  return ihs_pv_post_platform_task != nullptr &&
         ihs_pv_is_platform_thread != nullptr &&
         ihs_pv_is_platform_thread() == 1;
}

}  // namespace

// The cameras PipeWire lists now, for naming them.
static std::vector<CameraNode> ListCameraNodes() {
  std::vector<CameraNode> nodes;
  for (const NodeInfo& node : pipewire_graph::instance().getCameraNodes()) {
    nodes.push_back({node.id, node.name, node.description});
  }
  return nodes;
}

// Where |node|'s camera is, from its PipeWire device, and that device's API in
// |api|, which is left as it is where there is none.
static CameraPlacement PlaceNode(const NodeInfo& node, std::string* api) {
  if (!node.device_id) {
    return {};
  }
  const auto props =
      pipewire_graph::instance().getDeviceProperties(*node.device_id);
  if (!props) {
    return {};
  }
  const auto value = [&props](const char* key) -> std::string_view {
    const auto it = props->find(key);
    return it != props->end() ? std::string_view(it->second)
                              : std::string_view();
  };
  *api = value("device.api");
  return PlaceCamera(value("api.libcamera.location"),
                     value("api.libcamera.rotation"));
}

// Says so rather than let an app wait, or take it that a video was saved.
static FlutterError RecordingNotImplemented() {
  return FlutterError("not_implemented",
                      "Recording a video is not implemented.");
}

void CameraPlugin::RegisterWithRegistrar(
    flutter::PluginRegistrarDesktop* registrar) {
  auto plugin =
      std::make_unique<CameraPlugin>(registrar, registrar->messenger());
  SetUp(registrar->messenger(), plugin.get());
  registrar->AddPlugin(std::move(plugin));
}

CameraPlugin::CameraPlugin(flutter::PluginRegistrarDesktop* plugin_registrar,
                           flutter::BinaryMessenger* /*messenger*/)
    : registrar_(plugin_registrar) {
  {
    const std::lock_guard lock(g_plugins_mutex);
    token_ = g_next_token++;
    g_plugins.emplace(token_, this);
  }
  if (!pipewire_graph::instance().initialize()) {
    ihs::log::error("failed to initialize PipeWire manager!");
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
          // Frames come on PipeWire's thread, and the sink is not to be used
          // there.
          return std::make_unique<
              flutter::StreamHandlerError<flutter::EncodableValue>>(
              "not_supported",
              "This shell cannot run tasks on the platform thread.", nullptr);
        }
        const auto camera = ImageStreamCamera(args);
        if (camera && !FindStream(*camera)) {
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

void CameraPlugin::WatchOrientation(const CameraPlacement& placement) {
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
void CameraPlugin::OnOrientationTask(void* user_data) {
  CameraPlugin* plugin = nullptr;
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

void CameraPlugin::SendOrientation() {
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

void CameraPlugin::DisposeAll() {
  std::vector<int64_t> texture_ids;
  texture_ids.reserve(TextureId_CameraStream.size());
  for (const auto& [texture_id, stream] : TextureId_CameraStream) {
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

CameraPlugin::~CameraPlugin() {
  {
    const std::lock_guard lock(g_plugins_mutex);
    g_plugins.erase(token_);
  }
  while (!image_streams_.empty()) {
    RemoveImageStream(image_streams_.begin()->first);
  }
  // The streams stop on the PipeWire loop, so they go before it does.
  TextureId_CameraStream.clear();
  // As do the recordings, which are written to the end.
  while (!recordings_.empty()) {
    ForgetRecording(recordings_.begin()->first);
  }
  for (std::thread& thread : finishing_) {
    thread.join();
  }
  while (!captures_.empty()) {
    ForgetCapture(captures_.begin()->first);
  }
  pipewire_graph::instance().shutdown();
}

std::shared_ptr<camera_stream> CameraPlugin::FindStream(
    const int64_t texture_id) const {
  const auto it = TextureId_CameraStream.find(texture_id);
  return it == TextureId_CameraStream.end() ? nullptr : it->second;
}

bool CameraPlugin::Connect() {
  auto& mgr = pipewire_graph::instance();
  if (mgr.lost()) {
    // They are on the connection that is about to go.  What they reported is
    // still passed on.
    for (const auto& [id, stream] : TextureId_CameraStream) {
      stream->Stop();
    }
    // One that is beginning may be looking for its source of sound there.
    for (auto& [id, entry] : recordings_) {
      if (entry.worker.joinable()) {
        entry.worker.join();
      }
    }
    for (std::thread& thread : finishing_) {
      thread.join();
    }
    finishing_.clear();
    mgr.shutdown();
  }
  return mgr.initialize();
}

void CameraPlugin::OnChange(Change change) {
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
void CameraPlugin::OnPlatformTask(void* user_data) {
  CameraPlugin* plugin = nullptr;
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

void CameraPlugin::HandleChanges() {
  std::vector<Change> changes;
  {
    const std::lock_guard lock(changes_mutex_);
    changes.swap(changes_);
  }
  for (const auto& [texture_id, run, error] : changes) {
    const auto stream = FindStream(texture_id);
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

void CameraPlugin::SendEnded(const int64_t texture_id,
                             const std::string& why) const {
  flutter::MethodChannel<> channel(
      registrar_->messenger(),
      "plugins.flutter.io/camera_linux/camera" + std::to_string(texture_id),
      &flutter::StandardMethodCodec::GetInstance());
  channel.InvokeMethod(
      "error",
      std::make_unique<flutter::EncodableValue>(flutter::EncodableMap{
          {flutter::EncodableValue("description"),
           flutter::EncodableValue("The camera stopped: " + why + ".")}}));
  channel.InvokeMethod("camera_closing", nullptr);
}

ErrorOr<flutter::EncodableList> CameraPlugin::GetCameraDescriptions() {
  flutter::EncodableList list;
  pipewire_graph& mgr = pipewire_graph::instance();
  if (Connect() && !mgr.waitForFirstList()) {
    ihs::log::error("[camera_plugin] PipeWire does not answer.");
  }

  const std::vector<NodeInfo> nodes = mgr.getCameraNodes();
  std::vector<CameraNode> cameras;
  cameras.reserve(nodes.size());
  for (const NodeInfo& node : nodes) {
    cameras.push_back({node.id, node.name, node.description});
  }
  const std::vector<NamedCamera> named = NameCameras(cameras);
  for (size_t i = 0; i < named.size(); ++i) {
    std::string api = "no device";
    const CameraPlacement placement = PlaceNode(nodes[i], &api);
    WatchOrientation(placement);
    ihs::log::debug("[camera_plugin] detected camera: {} (node {}, {}), {}, {}",
                    named[i].name, named[i].id, api,
                    LensDirectionName(placement.lens_direction),
                    placement.sensor_orientation);
    list.emplace_back(flutter::EncodableMap{
        {flutter::EncodableValue("name"),
         flutter::EncodableValue(named[i].name)},
        {flutter::EncodableValue("lensDirection"),
         flutter::EncodableValue(
             std::string(LensDirectionName(placement.lens_direction)))},
        {flutter::EncodableValue("sensorOrientation"),
         flutter::EncodableValue(placement.sensor_orientation)},
    });
  }
  return ErrorOr<flutter::EncodableList>(std::move(list));
}

ErrorOr<flutter::EncodableList> CameraPlugin::GetAvailableCameras() {
  flutter::EncodableList list;
  pipewire_graph& mgr = pipewire_graph::instance();
  // The server may have started, or started again, after the shell.
  if (Connect() && !mgr.waitForFirstList()) {
    ihs::log::error("[camera_plugin] PipeWire does not answer.");
  }

  for (const NamedCamera& camera : NameCameras(ListCameraNodes())) {
    ihs::log::debug("[camera_plugin] detected camera: {} (node {})",
                    camera.name, camera.id);
    list.emplace_back(std::in_place_type<std::string>, camera.name);
  }
  return ErrorOr<flutter::EncodableList>(std::move(list));
}

std::optional<CameraMode> CameraPlugin::ChooseMode(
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

  std::optional<std::vector<CameraOffer>> offers;
  uint32_t id = 0;
  const char* const end = camera_id.data() + camera_id.size();
  auto& mgr = pipewire_graph::instance();
  if (const auto parsed = std::from_chars(camera_id.data(), end, id);
      parsed.ec == std::errc() && parsed.ptr == end && Connect() &&
      mgr.waitForFirstList()) {
    offers = mgr.getCameraOffers(id);
  }
  if (!offers) {
    // Not there, or no answer: initialize() finds out which.
    CameraMode mode;
    mode.format = wish.format.value_or(CameraFormat::kYuy2);
    return mode;
  }
  return ChooseCameraMode(*offers, wish);
}

void CameraPlugin::Create(
    const std::string& camera_id,
    const PlatformMediaSettings& settings,
    const std::function<void(ErrorOr<int64_t> reply)> result) {
  // The name availableCameras gave, or a node number.  One that is not there
  // goes on as it is: initialize() reports it.
  std::string node = camera_id;
  if (Connect() && pipewire_graph::instance().waitForFirstList()) {
    if (const auto id = FindCamera(ListCameraNodes(), camera_id)) {
      node = std::to_string(*id);
    }
  }
  ihs::log::debug("[camera_plugin] create {}: node {}", camera_id, node);
  // Each create has a stream and texture of its own, even for a camera that
  // is open already, so disposing of one leaves the others showing.
  const auto mode = ChooseMode(node, settings);
  if (!mode) {
    result(ErrorOr<int64_t>(
        FlutterError("unsupported_format",
                     "The camera offers no format that can be shown.")));
    return;
  }
  auto new_camera = std::make_shared<camera_stream>(registrar_, node, *mode);
  auto listened = std::make_shared<std::atomic<bool>>(false);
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
    return listened->load() || SharedStreamWants(texture_id);
  };
  new_camera->wants_image_frames = [wants_images, slot = video.slot] {
    if (wants_images()) {
      return true;
    }
    const std::lock_guard lock(slot->mutex);
    return slot->recording != nullptr;
  };

  new_camera->on_image_frame = [this, texture_id = new_camera->texture_id(),
                                wants_images, slot = video.slot](
                                   camera_stream::I420Frame frame) {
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
    if (wants_images()) {
      OnImageFrame(texture_id, std::move(frame));
    }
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
  TextureId_CameraStream.insert({texture_id, std::move(new_camera)});
  video_options_[texture_id] = std::move(video);
  Capture& capture = captures_[texture_id];
  for (const NodeInfo& info : pipewire_graph::instance().getCameraNodes()) {
    if (std::to_string(info.id) == node) {
      std::string api;
      capture.placement = PlaceNode(info, &api);
    }
  }
  if (capture.placement.lens_direction == LensDirection::kBack) {
    capture.flash = plugin_common_camera::FlashLed::Find();
  }
  WatchOrientation(capture.placement);
  AddImageStream(texture_id, std::move(listened));
  ihs::log::debug("[camera_plugin] camera_id {}'s texture_id: {}", camera_id,
                  texture_id);
  result(ErrorOr<int64_t>(texture_id));
}

void CameraPlugin::Initialize(
    const int64_t texture_id,
    const std::function<void(ErrorOr<PlatformSize> reply)> result) {
  const auto camera_stream = FindStream(texture_id);
  if (!camera_stream) {
    result(ErrorOr<PlatformSize>(
        FlutterError("camera_not_found", "No camera for this texture id.")));
    return;
  }

  if (initializing_.find(texture_id) != initializing_.end()) {
    result(ErrorOr<PlatformSize>(FlutterError(
        "already_initializing", "The camera is being initialized already.")));
    return;
  }
  const PlatformSize size(camera_stream->camera_width(),
                          camera_stream->camera_height());
  if (camera_stream->showing()) {
    result(ErrorOr(size));
    return;
  }

  ihs::log::debug("[camera_plugin] start the stream for camera_id: {}",
                  camera_stream->camera_id());
  ResetControls(texture_id);
  if (!Connect() || !camera_stream->Start(camera_stream->camera_id())) {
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

std::optional<FlutterError> CameraPlugin::Dispose(const int64_t texture_id) {
  ihs::log::debug("[camera_plugin] dispose texture_id: {}", texture_id);
  const auto stream = FindStream(texture_id);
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
  TextureId_CameraStream.erase(texture_id);
  return {};
}

void CameraPlugin::TakePicture(
    const int64_t texture_id,
    const std::function<void(ErrorOr<std::string> reply)> result) {
  ihs::log::debug("[camera_plugin] take picture for texture_id: {}",
                  texture_id);
  const auto stream = FindStream(texture_id);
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
  using Flash = camera_stream::Flash;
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
void CameraPlugin::Reply(Picture picture) {
  if (!picture.path) {
    picture.reply(ErrorOr<std::string>(
        FlutterError("capture_failed", "Could not save the picture.")));
    return;
  }
  picture.reply(ErrorOr(std::move(*picture.path)));
}

// static
void CameraPlugin::OnPictureTask(void* user_data) {
  CameraPlugin* plugin = nullptr;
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

void CameraPlugin::ReplyPictures() {
  std::vector<Picture> pictures;
  {
    const std::lock_guard lock(pictures_mutex_);
    pictures.swap(pictures_);
  }
  for (Picture& picture : pictures) {
    Reply(std::move(picture));
  }
}

int CameraPlugin::TurnFor(const Capture& capture) const {
  const int held = held_;
  return PictureTurn(
      capture.placement, capture.locked,
      held < 0
          ? std::nullopt
          : std::optional(
                static_cast<plugin_common_camera::DeviceOrientation>(held)));
}

void CameraPlugin::ForgetCapture(const int64_t texture_id) {
  const auto it = captures_.find(texture_id);
  if (it == captures_.end()) {
    return;
  }
  if (it->second.flash && *it->second.flash_mode == FlashMode::kTorch) {
    it->second.flash->Set(false);
  }
  captures_.erase(it);
}

std::optional<FlutterError> CameraPlugin::LockCaptureOrientation(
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

std::optional<FlutterError> CameraPlugin::UnlockCaptureOrientation(
    const int64_t texture_id) {
  const auto it = captures_.find(texture_id);
  if (it == captures_.end()) {
    return FlutterError("camera_not_found", "No camera for this texture id.");
  }
  it->second.locked.reset();
  return std::nullopt;
}

std::optional<FlutterError> CameraPlugin::SetFlashMode(
    const int64_t texture_id,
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

CameraPlugin::Recording* CameraPlugin::FindRecording(const int64_t texture_id) {
  const auto it = recordings_.find(texture_id);
  return it == recordings_.end() ? nullptr : &it->second;
}

void CameraPlugin::StartVideoRecording(
    const int64_t texture_id,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  const auto stream = FindStream(texture_id);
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

  const auto recording = std::make_shared<CameraRecording>(std::move(settings));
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

void CameraPlugin::StopVideoRecording(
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

std::optional<FlutterError> CameraPlugin::PauseVideoRecording(
    const int64_t texture_id) {
  const Recording* entry = FindRecording(texture_id);
  if (entry == nullptr || entry->busy) {
    return FlutterError("not_recording", "No video is being recorded.");
  }
  entry->recording->Pause();
  return std::nullopt;
}

std::optional<FlutterError> CameraPlugin::ResumeVideoRecording(
    const int64_t texture_id) {
  const Recording* entry = FindRecording(texture_id);
  if (entry == nullptr || entry->busy) {
    return FlutterError("not_recording", "No video is being recorded.");
  }
  entry->recording->Resume();
  return std::nullopt;
}

void CameraPlugin::ForgetRecording(const int64_t texture_id) {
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

void CameraPlugin::Post(std::function<void()> task) {
  {
    const std::lock_guard lock(tasks_mutex_);
    tasks_.push_back(std::move(task));
  }
  // NOLINTNEXTLINE(performance-no-int-to-ptr)
  ihs_pv_post_platform_task(&OnTask, reinterpret_cast<void*>(token_));
}

// static
void CameraPlugin::OnTask(void* user_data) {
  CameraPlugin* plugin = nullptr;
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

std::optional<std::vector<Control>> CameraPlugin::Controls(
    const int64_t texture_id,
    uint32_t* node) {
  const auto camera_stream = FindStream(texture_id);
  if (!camera_stream) {
    return std::nullopt;
  }
  const std::string id = camera_stream->camera_id();
  uint32_t parsed = 0;
  if (const auto [ptr, ec] =
          std::from_chars(id.data(), id.data() + id.size(), parsed);
      ec != std::errc() || ptr != id.data() + id.size()) {
    return std::nullopt;
  }
  *node = parsed;
  auto& mgr = pipewire_graph::instance();
  auto controls = Connect() ? mgr.getNodeControls(parsed) : std::nullopt;
  return controls ? std::move(*controls) : std::vector<Control>{};
}

std::optional<ControlRange> CameraPlugin::ZoomRange(const int64_t texture_id,
                                                    uint32_t* node) {
  const auto controls = Controls(texture_id, node);
  if (!controls) {
    return std::nullopt;
  }
  if (const Control* zoom =
          FindControl(*controls, kZoomAbsoluteControl, Control::Kind::kRange)) {
    return zoom->range;
  }
  // No zoom: a range of one level.
  return ControlRange{};
}

ErrorOr<double> CameraPlugin::GetMinZoomLevel(const int64_t texture_id) {
  if (!FindStream(texture_id)) {
    return ErrorOr<double>(
        FlutterError("camera_not_found", "No camera for this texture id."));
  }
  return ErrorOr<double>(1.0);
}

ErrorOr<double> CameraPlugin::GetMaxZoomLevel(const int64_t texture_id) {
  uint32_t node = 0;
  const auto range = ZoomRange(texture_id, &node);
  if (!range) {
    return ErrorOr<double>(
        FlutterError("camera_not_found", "No camera for this texture id."));
  }
  return ErrorOr<double>(MaxZoomLevel(*range));
}

std::optional<FlutterError> CameraPlugin::SetZoomLevel(const int64_t texture_id,
                                                       const double zoom) {
  uint32_t node = 0;
  const auto range = ZoomRange(texture_id, &node);
  if (!range) {
    return FlutterError("camera_not_found", "No camera for this texture id.");
  }
  const double max = MaxZoomLevel(*range);
  // A little over, as the level is a double the app may have worked out.
  if (!(zoom >= 1.0 - 1e-6 && zoom <= max + 1e-6)) {
    return FlutterError(
        "ZOOM_ERROR",
        fmt::format("Zoom level {} is not from 1 to {}.", zoom, max));
  }
  if (range->max <= range->min) {
    // No zoom, and none asked for.
    return std::nullopt;
  }
  const int32_t value = ZoomValue(*range, zoom);
  ihs::log::debug("[camera_plugin] zoom {} on node {}: {}", zoom, node, value);
  if (!pipewire_graph::instance().setNodeControl(node, kZoomAbsoluteControl,
                                                 value)) {
    return FlutterError("ZOOM_ERROR", "PipeWire did not take the zoom.");
  }
  return std::nullopt;
}

bool CameraPlugin::ExposureControls::offsets() const {
  return menu != nullptr && time != nullptr && ManualExposureMode(*menu);
}

CameraPlugin::ExposureControls CameraPlugin::FindExposureControls(
    const std::vector<Control>& controls) {
  ExposureControls found;
  found.menu =
      FindControl(controls, kAutoExposureControl, Control::Kind::kMenu);
  found.time = FindControl(controls, kExposureControl, Control::Kind::kRange);
  if (found.time == nullptr) {
    found.time =
        FindControl(controls, kExposureAbsoluteControl, Control::Kind::kRange);
  }
  return found;
}

void CameraPlugin::ResetControls(const int64_t texture_id) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return;
  }
  exposure_.erase(node);
  auto& mgr = pipewire_graph::instance();
  if (const ExposureControls exposure = FindExposureControls(*controls);
      exposure.menu != nullptr) {
    if (const auto mode = AutoExposureMode(*exposure.menu)) {
      mgr.setNodeControl(node, kAutoExposureControl, *mode);
    }
  }
  if (FindControl(*controls, kAutoFocusControl, Control::Kind::kBool)) {
    mgr.setNodeControl(node, kAutoFocusControl, 1, Control::Kind::kBool);
  }
}

std::optional<FlutterError> CameraPlugin::SetExposureLocked(
    const int64_t texture_id,
    const bool locked) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return FlutterError("camera_not_found", "No camera for this texture id.");
  }
  const ExposureControls exposure = FindExposureControls(*controls);
  const auto mode = exposure.menu == nullptr ? std::nullopt
                    : locked ? ManualExposureMode(*exposure.menu)
                             : AutoExposureMode(*exposure.menu);
  if (!mode) {
    if (!locked && exposure.menu == nullptr) {
      // A camera without the control chooses its exposure itself.
      return std::nullopt;
    }
    return FlutterError("EXPOSURE_ERROR",
                        locked ? "This camera's exposure cannot be locked."
                               : "This camera cannot choose its exposure.");
  }
  auto& mgr = pipewire_graph::instance();
  ExposureState& state = exposure_[node];
  if (!locked && state.locked && exposure.time != nullptr &&
      state.offset != 0.0) {
    // Back to the time it was locked at, which it may read when locked again.
    mgr.setNodeControl(node, exposure.time->id, state.base);
  }
  if (locked && exposure.time != nullptr) {
    // The time it has now, which a camera in auto exposure may give as the
    // one it chose.
    state.base = exposure.time->range.def;
    if (const auto values = mgr.getNodeValues(node)) {
      if (const auto it = values->find(exposure.time->id);
          it != values->end()) {
        state.base = it->second;
      }
    }
  }
  ihs::log::debug("[camera_plugin] exposure {} on node {}",
                  locked ? "locked" : "auto", node);
  if (!mgr.setNodeControl(node, kAutoExposureControl, *mode)) {
    return FlutterError("EXPOSURE_ERROR",
                        "PipeWire did not take the exposure mode.");
  }
  state.locked = locked;
  if (locked && exposure.time != nullptr && state.offset != 0.0) {
    mgr.setNodeControl(
        node, exposure.time->id,
        ExposureValue(exposure.time->range, state.base, state.offset));
  }
  return std::nullopt;
}

ErrorOr<double> CameraPlugin::GetMinExposureOffset(const int64_t texture_id) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return ErrorOr<double>(
        FlutterError("camera_not_found", "No camera for this texture id."));
  }
  return ErrorOr<double>(
      FindExposureControls(*controls).offsets() ? -kMaxExposureOffset : 0.0);
}

ErrorOr<double> CameraPlugin::GetMaxExposureOffset(const int64_t texture_id) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return ErrorOr<double>(
        FlutterError("camera_not_found", "No camera for this texture id."));
  }
  return ErrorOr<double>(
      FindExposureControls(*controls).offsets() ? kMaxExposureOffset : 0.0);
}

ErrorOr<double> CameraPlugin::GetExposureOffsetStepSize(
    const int64_t texture_id) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return ErrorOr<double>(
        FlutterError("camera_not_found", "No camera for this texture id."));
  }
  return ErrorOr<double>(
      FindExposureControls(*controls).offsets() ? kExposureOffsetStep : 0.0);
}

ErrorOr<double> CameraPlugin::SetExposureOffset(const int64_t texture_id,
                                                const double offset) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return ErrorOr<double>(
        FlutterError("camera_not_found", "No camera for this texture id."));
  }
  const ExposureControls exposure = FindExposureControls(*controls);
  const double most = exposure.offsets() ? kMaxExposureOffset : 0.0;
  // A little over, as the offset is a double the app may have worked out.
  if (!(std::abs(offset) <= most + 1e-6)) {
    return ErrorOr<double>(
        FlutterError("EXPOSURE_OFFSET_ERROR",
                     fmt::format("Exposure offset {} is not from {} to {}.",
                                 offset, -most, most)));
  }
  if (!exposure.offsets()) {
    return ErrorOr<double>(0.0);
  }
  const double rounded = RoundExposureOffset(offset);
  ExposureState& state = exposure_[node];
  if (!state.locked) {
    if (rounded != 0.0) {
      return ErrorOr<double>(
          FlutterError("EXPOSURE_OFFSET_ERROR",
                       "This camera takes an exposure offset only with its "
                       "exposure locked."));
    }
    state.offset = 0.0;
    return ErrorOr<double>(0.0);
  }
  const int32_t value =
      ExposureValue(exposure.time->range, state.base, rounded);
  ihs::log::debug("[camera_plugin] exposure offset {} on node {}: {}", rounded,
                  node, value);
  if (!pipewire_graph::instance().setNodeControl(node, exposure.time->id,
                                                 value)) {
    return ErrorOr<double>(FlutterError(
        "EXPOSURE_OFFSET_ERROR", "PipeWire did not take the exposure time."));
  }
  state.offset = rounded;
  return ErrorOr<double>(rounded);
}

std::optional<FlutterError> CameraPlugin::SetFocusLocked(
    const int64_t texture_id,
    const bool locked) {
  uint32_t node = 0;
  const auto controls = Controls(texture_id, &node);
  if (!controls) {
    return FlutterError("camera_not_found", "No camera for this texture id.");
  }
  const Control* focus =
      FindControl(*controls, kAutoFocusControl, Control::Kind::kBool);
  if (focus == nullptr) {
    // A fixed focus is as good as either.
    return std::nullopt;
  }
  ihs::log::debug("[camera_plugin] focus {} on node {}",
                  locked ? "locked" : "auto", node);
  if (!pipewire_graph::instance().setNodeControl(
          node, kAutoFocusControl, locked ? 0 : 1, Control::Kind::kBool)) {
    return FlutterError("FOCUS_ERROR", "PipeWire did not take the focus mode.");
  }
  return std::nullopt;
}

void CameraPlugin::PausePreview(
    const int64_t texture_id,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  ihs::log::debug("[camera_plugin] pause preview texture_id: {}", texture_id);
  const auto camera_stream = FindStream(texture_id);
  if (!camera_stream) {
    result(FlutterError("camera_not_found", "No camera for this texture id."));
    return;
  }
  camera_stream->PauseStream();
  result({});
}

void CameraPlugin::ResumePreview(
    const int64_t texture_id,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  ihs::log::debug("[camera_plugin] resume preview");
  const auto camera_stream = FindStream(texture_id);
  if (!camera_stream) {
    result(FlutterError("camera_not_found", "No camera for this texture id."));
    return;
  }
  camera_stream->ResumeStream();
  result({});
}

void CameraPlugin::AddImageStream(const int64_t texture_id,
                                  std::shared_ptr<std::atomic<bool>> listened) {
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
              const flutter::EncodableValue* /*args*/,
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
            *it->second.listened = true;
            return nullptr;
          },
          /* on_cancel */
          [this, texture_id](const flutter::EncodableValue* /*args*/)
              -> std::unique_ptr<
                  flutter::StreamHandlerError<flutter::EncodableValue>> {
            if (const auto it = image_streams_.find(texture_id);
                it != image_streams_.end()) {
              *it->second.listened = false;
              it->second.sink.reset();
            }
            return nullptr;
          }));
}

void CameraPlugin::RemoveImageStream(const int64_t texture_id) {
  const auto it = image_streams_.find(texture_id);
  if (it == image_streams_.end()) {
    return;
  }
  *it->second.listened = false;
  if (it->second.sink) {
    it->second.sink->EndOfStream();
  }
  // Takes the handler off the messenger.
  it->second.channel->SetStreamHandler(nullptr);
  image_streams_.erase(it);
}

void CameraPlugin::StartImageStream() {
  image_stream_active_ = true;
}

void CameraPlugin::StopImageStream() {
  image_stream_active_ = false;
}

// static
std::optional<int64_t> CameraPlugin::ImageStreamCamera(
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

bool CameraPlugin::SharedStreamWants(const int64_t texture_id) const {
  if (!image_stream_active_) {
    return false;
  }
  const int64_t camera = image_camera_;
  return camera == kAnyCamera || camera == texture_id;
}

void CameraPlugin::OnImageFrame(const int64_t texture_id,
                                camera_stream::I420Frame frame) {
  if (ihs_pv_post_platform_task == nullptr) {
    return;
  }
  bool post = false;
  {
    const std::lock_guard lock(image_mutex_);
    post = pending_images_.empty();
    pending_images_.insert_or_assign(texture_id, std::move(frame));
  }
  if (post) {
    // As in OnChange: the token is not a pointer.
    // NOLINTNEXTLINE(performance-no-int-to-ptr)
    ihs_pv_post_platform_task(&OnImageTask, reinterpret_cast<void*>(token_));
  }
}

// static
void CameraPlugin::OnImageTask(void* user_data) {
  CameraPlugin* plugin = nullptr;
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

void CameraPlugin::SendPendingImages() {
  std::map<int64_t, camera_stream::I420Frame> pending;
  {
    const std::lock_guard lock(image_mutex_);
    pending.swap(pending_images_);
  }
  for (auto& [texture_id, frame] : pending) {
    // Not from a camera disposed of since.
    if (!FindStream(texture_id)) {
      continue;
    }
    // Its own stream, and the shared one if that is listened to for it.  The
    // listens may have ended since the frame was kept.
    flutter::EventSink<flutter::EncodableValue>* own = nullptr;
    if (const auto it = image_streams_.find(texture_id);
        it != image_streams_.end() && it->second.listened->load()) {
      own = it->second.sink.get();
    }
    flutter::EventSink<flutter::EncodableValue>* shared =
        SharedStreamWants(texture_id) ? image_sink_.get() : nullptr;
    if (!own && !shared) {
      continue;
    }
    const auto event = EncodeI420Frame(std::move(frame));
    if (own) {
      own->Success(event);
    }
    if (shared) {
      shared->Success(event);
    }
  }
}

// static
flutter::EncodableValue CameraPlugin::EncodeI420Frame(
    camera_stream::I420Frame frame) {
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
