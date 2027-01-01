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

#include <map>
#include <optional>
#include <vector>

#include <flutter/method_channel.h>
#include <flutter/plugin_registrar.h>
#include <flutter/plugin_registrar_homescreen.h>

#include "camera/device_orientation.h"
#include "camera/flash_led.h"
#include "camera_controls.h"
#include "camera_placement.h"
#include "camera_recording.h"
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
  ErrorOr<flutter::EncodableList> GetCameraDescriptions() override;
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
  // Pictures are turned for |orientation|, a DeviceOrientation's name, until
  // unlocked.
  std::optional<FlutterError> LockCaptureOrientation(
      int64_t texture_id,
      const std::string& orientation) override;
  std::optional<FlutterError> UnlockCaptureOrientation(
      int64_t texture_id) override;
  // |mode| is a FlashMode's name.
  std::optional<FlutterError> SetFlashMode(int64_t texture_id,
                                           const std::string& mode) override;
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
  std::optional<FlutterError> PauseVideoRecording(int64_t texture_id) override;
  std::optional<FlutterError> ResumeVideoRecording(int64_t texture_id) override;
  // Starts recording video with the given camera.
  void StartVideoRecording(
      int64_t texture_id,
      std::function<void(std::optional<FlutterError> reply)> result) override;
  // Finishes recording video with the given camera, and returns the path to
  // the resulting file.
  void StopVideoRecording(
      int64_t texture_id,
      std::function<void(ErrorOr<std::string> reply)> result) override;
  // Starts the preview stream for the given camera.
  void PausePreview(
      int64_t texture_id,
      std::function<void(std::optional<FlutterError> reply)> result) override;
  // Resumes the preview stream for the given camera.
  void ResumePreview(
      int64_t texture_id,
      std::function<void(std::optional<FlutterError> reply)> result) override;

  // Disallow copy and assign.
  CameraPlugin(const CameraPlugin&) = delete;
  CameraPlugin& operator=(const CameraPlugin&) = delete;

 private:
  // Read on PipeWire's thread.
  std::atomic<bool> image_stream_active_{false};
  // The camera whose frames the image stream sends, by texture id: the one
  // its listen named, or any when it named none.
  static constexpr int64_t kAnyCamera = -1;
  std::atomic<int64_t> image_camera_{kAnyCamera};

  flutter::PluginRegistrarDesktop* registrar_{};
  std::map<std::string,
           std::unique_ptr<flutter::EventChannel<flutter::EncodableValue>>>
      event_channels_;
  std::map<std::string, std::unique_ptr<flutter::StreamHandler<>>>
      stream_handlers_;

  std::map<int64_t, std::shared_ptr<camera_stream>> TextureId_CameraStream;

  // How a camera takes its pictures, by texture id.
  enum class FlashMode { kOff, kAuto, kAlways, kTorch };
  struct Capture {
    CameraPlacement placement;
    std::optional<plugin_common_camera::DeviceOrientation> locked;
    // Only back cameras have one.
    std::optional<plugin_common_camera::FlashLed> flash;
    // Read on the thread of a picture under way too.
    std::shared_ptr<std::atomic<FlashMode>> flash_mode =
        std::make_shared<std::atomic<FlashMode>>(FlashMode::kOff);
  };
  std::map<int64_t, Capture> captures_;

  // The recording that a camera's pictures go to: null while there is none.
  // Shared with the stream's callbacks, on PipeWire's thread.
  struct RecordingSlot {
    std::mutex mutex;
    std::shared_ptr<CameraRecording> recording;
  };
  // A camera's recording, from its start until its file is written.
  struct Recording {
    std::shared_ptr<CameraRecording> recording;
    // Begins or finishes it.
    std::thread worker;
    bool busy{true};
  };
  // What a camera was created with for its videos.
  struct VideoOptions {
    bool sound{};
    int64_t video_bitrate{};
    int64_t sound_bitrate{};
    std::shared_ptr<RecordingSlot> slot = std::make_shared<RecordingSlot>();
  };
  // By texture id.
  std::map<int64_t, VideoOptions> video_options_;
  std::map<int64_t, Recording> recordings_;
  // Finish the recordings of cameras that were disposed of.
  std::vector<std::thread> finishing_;
  // Ends the recording of a camera that is going, and keeps its file.
  void ForgetRecording(int64_t texture_id);
  // The recording under way on |texture_id|, or null.
  Recording* FindRecording(int64_t texture_id);

  // Runs |task| on the platform thread, unless the plugin has gone by then.
  void Post(std::function<void()> task);
  static void OnTask(void* user_data);
  std::mutex tasks_mutex_;
  std::vector<std::function<void()>> tasks_;
  // Puts out a torch left on.
  void ForgetCapture(int64_t texture_id);
  // How the device is held, from its accelerometer once a built-in camera is
  // found.  -1 until it is known.  Written on the watcher's thread, so it
  // comes before that.
  std::atomic<int> held_{-1};
  std::unique_ptr<plugin_common_camera::DeviceOrientationWatcher>
      orientation_watcher_;
  // Starts that watcher for a built-in camera: |placement| tells how the device
  // is made to be held.
  void WatchOrientation(const CameraPlacement& placement);
  bool made_for_portrait_{false};
  // Tells camera_linux how the device is held, once that is known.
  void SendOrientation();
  static void OnOrientationTask(void* user_data);
  // The counterclockwise turn for a picture taken now.
  [[nodiscard]] int TurnFor(const Capture& capture) const;

  // A picture's outcome, to be given to the app on the platform thread.
  struct Picture {
    std::optional<std::string> path;
    std::function<void(ErrorOr<std::string> reply)> reply;
  };
  std::mutex pictures_mutex_;
  std::vector<Picture> pictures_;
  static void OnPictureTask(void* user_data);
  void ReplyPictures();
  static void Reply(Picture picture);

  // The stream showing on |texture_id|, or null.
  [[nodiscard]] std::shared_ptr<camera_stream> FindStream(
      int64_t texture_id) const;

  // Connects to PipeWire if there is no connection, or if its server has gone.
  bool Connect();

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
  // Lets the camera on |texture_id| choose its exposure and focus, as
  // initialize() tells the app.
  void ResetControls(int64_t texture_id);

  // Per camera node: whether its exposure is locked, the exposure time it was
  // locked at, and the offset from that.
  struct ExposureState {
    bool locked{};
    int32_t base{};
    double offset{};
  };
  std::map<uint32_t, ExposureState> exposure_;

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
  std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>>
      lifecycle_channel_;
  // Disposes of every camera, as for a Dart side that started again.
  void DisposeAll();
  // Used on the platform thread only.
  std::unique_ptr<flutter::EventSink<flutter::EncodableValue>> image_sink_;
  void StartImageStream();
  void StopImageStream();
  // The cameraId of the image stream's listen arguments, if there is one.
  static std::optional<int64_t> ImageStreamCamera(
      const flutter::EncodableValue* args);
  // Whether the shared image stream wants frames from |texture_id|'s camera.
  // Called on PipeWire's thread too.
  [[nodiscard]] bool SharedStreamWants(int64_t texture_id) const;
  // A camera's own image stream, on camera_linux/image_stream/<texture id>,
  // so that cameras can stream at once.  The shared channel is kept for
  // callers that do not know of these.  Used on the platform thread only, but
  // for |listened|, which PipeWire's thread reads.
  struct ImageStream {
    std::unique_ptr<flutter::EventChannel<flutter::EncodableValue>> channel;
    std::unique_ptr<flutter::EventSink<flutter::EncodableValue>> sink;
    std::shared_ptr<std::atomic<bool>> listened;
  };
  std::map<int64_t, ImageStream> image_streams_;
  void AddImageStream(int64_t texture_id,
                      std::shared_ptr<std::atomic<bool>> listened);
  void RemoveImageStream(int64_t texture_id);
  // Called on PipeWire's thread: keeps the frame for the platform thread.
  void OnImageFrame(int64_t texture_id, camera_stream::I420Frame frame);
  static void OnImageTask(void* user_data);
  void SendPendingImages();
  static flutter::EncodableValue EncodeI420Frame(
      camera_stream::I420Frame frame);
  // The newest frame not yet sent from each camera, by texture id.  A task to
  // send them is posted when there are none, so a frame that comes before it
  // runs takes the place of its camera's last one.
  std::mutex image_mutex_;
  std::map<int64_t, camera_stream::I420Frame> pending_images_;
};
}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_CAMERA_PLUGIN_H
