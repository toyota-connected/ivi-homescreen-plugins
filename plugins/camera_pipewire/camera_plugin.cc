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
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <glib-2.0/glib.h>
#include <ihs/platform_view.h>
#include <jpeglib.h>

#include <flutter/event_stream_handler_functions.h>
#include <flutter/method_channel.h>
#include <flutter/plugin_registrar_homescreen.h>
#include <flutter/standard_method_codec.h>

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
    : mPreview(), registrar_(plugin_registrar) {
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
          const flutter::EncodableValue* /*args*/,
          std::unique_ptr<flutter::EventSink<flutter::EncodableValue>>&& sink)
          -> std::unique_ptr<
              flutter::StreamHandlerError<flutter::EncodableValue>> {
        ihs::log::info("[camera_plugin] image_stream on_listen");
        image_sink_ = std::move(sink);
        StartImageStream();  // start PipeWire or a test generator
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
}

CameraPlugin::~CameraPlugin() {
  {
    const std::lock_guard lock(g_plugins_mutex);
    g_plugins.erase(token_);
  }
  // The streams stop on the PipeWire loop, so they go before it does.
  TextureId_CameraStream.clear();
  CameraId_CameraStream.clear();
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

ErrorOr<flutter::EncodableList> CameraPlugin::GetAvailableCameras() {
  flutter::EncodableList list;
  pipewire_graph& mgr = pipewire_graph::instance();
  // The server may have started, or started again, after the shell.
  if (Connect() && !mgr.waitForFirstList()) {
    ihs::log::error("[camera_plugin] PipeWire does not answer.");
  }

  const auto cameras = mgr.getCameraNodes();
  for (auto camera : cameras) {
    ihs::log::debug("[camera_plugin] detected camera:  (camera_id: {})",
                    camera.id);
    list.emplace_back(std::in_place_type<std::string>,
                      std::to_string(camera.id));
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
    } else if (std::strcmp(format, "MJPEG") == 0) {
      wish.format = CameraFormat::kMjpeg;
    } else {
      ihs::log::error(
          "[camera_plugin] CAMERA_OUTPUT_FORMAT is {}: not YUY2 or "
          "MJPEG, so it is ignored",
          format);
    }
  }
  if (registrar_->texture_registrar()->TextureMakeCurrent()) {
    GLint limit = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &limit);
    registrar_->texture_registrar()->TextureClearCurrent();
    if (limit > 0) {
      wish.limit = static_cast<uint32_t>(limit);
    }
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
  ihs::log::debug("[camera_plugin] create camera_id: {}", camera_id);
  if (CameraId_CameraStream.find(camera_id) == CameraId_CameraStream.end()) {
    const auto mode = ChooseMode(camera_id, settings);
    if (!mode) {
      result(ErrorOr<int64_t>(
          FlutterError("unsupported_format",
                       "The camera offers no format that can be shown.")));
      return;
    }
    auto new_camera =
        std::make_shared<camera_stream>(registrar_, camera_id, *mode);
    new_camera->wants_image_frames = [this] {
      return image_stream_active_.load();
    };

    new_camera->on_image_frame =
        [this](const uint8_t* y, const int ys, const uint8_t* u_or_uv,
               const int us, const uint8_t* v, const int vs, const int w,
               const int h, const char* raw) {
          if (!image_stream_active_ || !image_sink_)
            return;

          struct Payload {
            CameraPlugin* self;
            std::vector<uint8_t> y, u, v;
            int ys, us, vs, w, h;
            std::string raw;
          };
          auto up = std::make_unique<Payload>(Payload{
              this,
              std::vector<uint8_t>(y, y + ys * h),
              std::vector<uint8_t>(u_or_uv, u_or_uv + us * ((h + 1) / 2)),
              (v ? std::vector<uint8_t>(v, v + vs * ((h + 1) / 2))
                 : std::vector<uint8_t>()),
              ys,
              us,
              vs,
              w,
              h,
              raw ? std::string(raw) : std::string("I420"),
          });

          // hand off to GLib; after release(), up no longer owns it
          Payload* p = up.release();

          g_main_context_invoke_full(
              nullptr, G_PRIORITY_DEFAULT,
              +[](gpointer data) -> gboolean {  // '+' forces C-function pointer
                auto* P = static_cast<Payload*>(data);
                if (P->self->image_sink_ && P->raw == "I420") {
                  P->self->SendI420Frame(P->y.data(), P->ys, P->u.data(), P->us,
                                         P->v.data(), P->vs, P->w, P->h);
                }
                return G_SOURCE_REMOVE;
              },
              p,
              +[](gpointer data) {  // exact GDestroyNotify
                delete static_cast<Payload*>(data);
              });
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
    CameraId_CameraStream.insert({camera_id, new_camera});
    TextureId_CameraStream.insert({new_camera->texture_id(), new_camera});
  }
  int64_t texture_id = CameraId_CameraStream[camera_id]->texture_id();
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

void CameraPlugin::blit_fb(uint8_t const* pixels) const {
  ihs::log::debug("[camera_plugin] blit_fb");
  texture_registrar_->TextureClearCurrent();
  glBindFramebuffer(GL_FRAMEBUFFER, mPreview.framebuffer);
  glViewport(0, 0, mPreview.width, mPreview.height);

  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_2D, mPreview.textureId);
  glUniform1i(0, 0);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
                  GL_LINEAR_MIPMAP_LINEAR);
  // The following call requires a 32-bit aligned source buffer
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, mPreview.width, mPreview.height, 0,
               GL_RGB, GL_UNSIGNED_BYTE, pixels);
  glGenerateMipmap(GL_TEXTURE_2D);

  glBindFramebuffer(GL_FRAMEBUFFER, GL_NONE);
  texture_registrar_->TextureClearCurrent();
  texture_registrar_->MarkTextureFrameAvailable(mPreview.textureId);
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
  // Forget the stream, which gives its texture back.  A later create for the
  // same camera makes a new one.
  TextureId_CameraStream.erase(texture_id);
  for (auto it = CameraId_CameraStream.begin();
       it != CameraId_CameraStream.end();) {
    it = it->second == stream ? CameraId_CameraStream.erase(it) : std::next(it);
  }
  return {};
}

void CameraPlugin::TakePicture(
    const int64_t texture_id,
    const std::function<void(ErrorOr<std::string> reply)> result) {
  ihs::log::debug("[camera_plugin] take picture for texture_id: {}",
                  texture_id);
  const auto it = TextureId_CameraStream.find(texture_id);
  if (it == TextureId_CameraStream.end() || !it->second) {
    result(ErrorOr<std::string>(
        FlutterError("camera_not_found", "No camera for this texture id.")));
    return;
  }
  auto path = it->second->takePicture();
  if (!path) {
    result(ErrorOr<std::string>(
        FlutterError("capture_failed", "Could not save the picture.")));
    return;
  }
  result(ErrorOr(std::move(*path)));
}

void CameraPlugin::StartVideoRecording(
    const int64_t /*camera_id*/,
    const std::function<void(std::optional<FlutterError> reply)> result) {
  result(RecordingNotImplemented());
}

void CameraPlugin::StopVideoRecording(
    const int64_t /*camera_id*/,
    const std::function<void(ErrorOr<std::string> reply)> result) {
  result(ErrorOr<std::string>(RecordingNotImplemented()));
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

void CameraPlugin::StartImageStream() {
  image_stream_active_ = true;
}

void CameraPlugin::StopImageStream() {
  image_stream_active_ = false;
}

void CameraPlugin::SendI420Frame(const uint8_t* y,
                                 int y_stride,
                                 const uint8_t* u,
                                 int u_stride,
                                 const uint8_t* v,
                                 int v_stride,
                                 int width,
                                 int height) const {
  if (!image_sink_) {
    return;
  }

  using flutter::EncodableList;
  using flutter::EncodableMap;
  using flutter::EncodableValue;

  // size math as size_t
  const auto y_size =
      static_cast<std::size_t>(y_stride) * static_cast<std::size_t>(height);
  const auto u_size =
      static_cast<std::size_t>(u_stride) * static_cast<std::size_t>(height / 2);
  const auto v_size =
      static_cast<std::size_t>(v_stride) * static_cast<std::size_t>(height / 2);

  auto yv = std::vector<std::uint8_t>(y, y + y_size);
  auto uvv = std::vector<std::uint8_t>(u, u + u_size);
  auto vv = std::vector<std::uint8_t>(v, v + v_size);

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

  image_sink_->Success(
      EncodableValue(std::in_place_type<EncodableMap>, std::move(event)));
}

}  // namespace camera_plugin
