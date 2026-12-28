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

#include <optional>

#include <flutter/method_channel.h>
#include <flutter/plugin_registrar.h>
#include <flutter/plugin_registrar_homescreen.h>

#include "camera_stream.h"
#include "event_channel.h"
#include "messages.g.h"
#include "plugins/common/common.h"

namespace camera_plugin {

class CameraPlugin final : public flutter::Plugin, public CameraApi {
 public:
  static void RegisterWithRegistrar(flutter::PluginRegistrarDesktop* registrar);
  CameraPlugin(flutter::PluginRegistrarDesktop* plugin_registrar,
               flutter::BinaryMessenger* messenger);

  ~CameraPlugin() override;

  // Returns the names of all the available capture devices.
  ErrorOr<flutter::EncodableList> GetAvailableCameras() override;
  // Creates a camera instance for the given device name and settings.
  void Create(const std::string& camera_id,
              const PlatformMediaSettings& settings,
              std::function<void(ErrorOr<int64_t> reply)> result) override;
  // Initializes a camera and returns the size of its preview, once its first
  // picture is up.  An error if there is none.
  void Initialize(
      int64_t texture_id,
      std::function<void(ErrorOr<PlatformSize> reply)> result) override;
  // Disposes a camera that is no longer in use.
  std::optional<FlutterError> Dispose(int64_t texture_id) override;
  // Takes a picture with the given camera and returns the path to the
  // resulting file.
  void TakePicture(
      int64_t texture_id,
      std::function<void(ErrorOr<std::string> reply)> result) override;
  // Starts recording video with the given camera.
  void StartVideoRecording(
      int64_t camera_id,
      std::function<void(std::optional<FlutterError> reply)> result) override;
  // Finishes recording video with the given camera, and returns the path to
  // the resulting file.
  void StopVideoRecording(
      int64_t camera_id,
      std::function<void(ErrorOr<std::string> reply)> result) override;
  // Starts the preview stream for the given camera.
  void PausePreview(
      int64_t texture_id,
      std::function<void(std::optional<FlutterError> reply)> result) override;
  // Resumes the preview stream for the given camera.
  void ResumePreview(
      int64_t texture_id,
      std::function<void(std::optional<FlutterError> reply)> result) override;
  void blit_fb(uint8_t const* pixels) const;

  // Disallow copy and assign.
  CameraPlugin(const CameraPlugin&) = delete;
  CameraPlugin& operator=(const CameraPlugin&) = delete;

 private:
  flutter::TextureRegistrar* texture_registrar_{};
  // Read on PipeWire's thread.
  std::atomic<bool> image_stream_active_{false};

  struct preview {
    bool is_initialized{};

    // The internal Flutter event channel instance.
    flutter::EventChannel<flutter::EncodableValue>* event_channel_;

    // The internal Flutter event sink instance, used to send events to the Dart
    // side.
    std::unique_ptr<flutter::EventSink<flutter::EncodableValue>> event_sink;

    GLuint textureId{};
    GLuint framebuffer{};
    GLuint program;
    GLsizei width, height;
    GLuint vertex_arr_id_{};

    // The Surface Descriptor sent to Flutter when a texture frame is available.
    std::unique_ptr<flutter::GpuSurfaceTexture> gpu_surface_texture;
    FlutterDesktopGpuSurfaceDescriptor descriptor{};
  } mPreview;

  flutter::PluginRegistrarDesktop* registrar_{};
  std::map<std::string,
           std::unique_ptr<flutter::EventChannel<flutter::EncodableValue>>>
      event_channels_;
  std::map<std::string, std::unique_ptr<flutter::StreamHandler<>>>
      stream_handlers_;

  std::map<std::string, std::shared_ptr<camera_stream>> CameraId_CameraStream;
  std::map<int64_t, std::shared_ptr<camera_stream>> TextureId_CameraStream;

  // The stream showing on |texture_id|, or null.
  [[nodiscard]] std::shared_ptr<camera_stream> FindStream(
      int64_t texture_id) const;

  // Connects to PipeWire if there is no connection, or if its server has gone.
  bool Connect();

  // What to ask the camera for, from what the app wants and what it offers.
  // Empty if it offers nothing that can be shown.
  std::optional<CameraMode> ChooseMode(const std::string& camera_id,
                                       const PlatformMediaSettings& settings);

  // What a stream reported on PipeWire's thread.
  struct Change {
    int64_t texture_id;
    int run;
    std::optional<std::string> error;
  };
  void OnChange(Change change);
  static void OnPlatformTask(void* user_data);
  void HandleChanges();
  // Tells the app that a preview has ended by itself.
  void SendEnded(int64_t texture_id, const std::string& why) const;

  // Finds this plugin in a posted task, which may outlive it.
  uintptr_t token_{};
  std::mutex changes_mutex_;
  std::vector<Change> changes_;
  // The initialize() calls without a reply yet, by texture id.
  std::map<int64_t, std::function<void(ErrorOr<PlatformSize> reply)>>
      initializing_;

  std::unique_ptr<flutter::EventChannel<flutter::EncodableValue>>
      image_channel_;
  // Used on the platform thread only.
  std::unique_ptr<flutter::EventSink<flutter::EncodableValue>> image_sink_;
  void StartImageStream();
  void StopImageStream();
  // Called on PipeWire's thread: keeps the frame for the platform thread.
  void OnImageFrame(int64_t texture_id, camera_stream::I420Frame frame);
  static void OnImageTask(void* user_data);
  void SendPendingImage();
  void SendI420Frame(camera_stream::I420Frame frame) const;
  // The newest frame not yet sent, and the texture of the camera it is from.
  // A task to send it is posted when there is none, so a frame that comes
  // before it runs takes the place of this one.
  struct PendingImage {
    int64_t texture_id;
    camera_stream::I420Frame frame;
  };
  std::mutex image_mutex_;
  std::optional<PendingImage> pending_image_;
};
}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_CAMERA_PLUGIN_H
