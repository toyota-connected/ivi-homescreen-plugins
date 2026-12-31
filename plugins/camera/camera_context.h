/*
 * Copyright 2023-2024 Toyota Connected North America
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
#ifndef FLUTTER_PLUGIN_CAMERA_CONTEXT_H_
#define FLUTTER_PLUGIN_CAMERA_CONTEXT_H_

#include <flutter/basic_message_channel.h>
#include <flutter/event_channel.h>
#include <shell/platform/embedder/embedder.h>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "camera/device_orientation.h"
#include "camera/flash_led.h"
#include "engine.h"
#include "libcamera_still.h"
#include "picture.h"

namespace camera_plugin {

using plugin_common_camera::DeviceOrientation;
using plugin_common_camera::DeviceOrientationWatcher;
using plugin_common_camera::FlashLed;

// The platform interface's flash modes.
enum class FlashMode { kOff, kAuto, kAlways, kTorch };
std::optional<FlashMode> ParseFlashMode(const std::string& name);

class CameraContext : public flutter::Plugin {
 public:
  // A picture saved, by its path, or why there is none.
  struct PictureResult {
    std::optional<std::string> path;
    std::string error;
  };
  using PictureDone = std::function<void(PictureResult)>;

  CameraContext(StillCameraInfo info,
                std::unique_ptr<StillCamera> still,
                const std::string& resolution_preset,
                std::optional<FlashLed> flash);
  ~CameraContext() override;

  std::string Initialize(flutter::PluginRegistrar* plugin_registrar,
                         int64_t camera_id,
                         const std::string& image_format_group);

  [[nodiscard]] const std::string& getCameraId() const { return info_.id; }

  // Sets the flash mode: torch lights the LED now, the others put it out.
  // False, with the reason in |error|, for a camera without a flash LED and
  // a mode other than off.
  bool SetFlashMode(FlashMode mode, std::string* error);

  // Pictures are turned for |orientation| until unlocked, whatever way the
  // device is held.
  void LockCaptureOrientation(DeviceOrientation orientation) {
    locked_orientation_ = orientation;
  }
  void UnlockCaptureOrientation() { locked_orientation_.reset(); }

  // Takes a picture on a thread of its own, turned for the locked
  // orientation or else |device|, and gives the outcome to |done| on that
  // thread.  False, with the reason in |error|, if one is being taken.
  bool TakePicture(DeviceOrientation device,
                   PictureDone done,
                   std::string* error);
  // Waits for the picture being taken, if one is.
  void WaitForPicture() {
    if (capture_thread_.joinable()) {
      capture_thread_.join();
    }
  }

 private:
  StillCameraInfo info_;
  std::unique_ptr<StillCamera> still_;
  StillOptions options_;
  std::optional<FlashLed> flash_;
  // Read by the capture thread too, to leave the torch as it was asked.
  std::atomic<FlashMode> flash_mode_{FlashMode::kOff};
  std::optional<DeviceOrientation> locked_orientation_;
  std::thread capture_thread_;
  std::atomic<bool> capturing_{false};

  // Captures, with the flash as |mode| says, and saves the picture turned
  // |rotation| degrees counterclockwise.  On the capture thread.
  PictureResult Capture(DeviceOrientation orientation, FlashMode mode);
  // Lights the flash for a picture, or puts it back as the mode says.
  void LightFlash(bool on);

  flutter::TextureRegistrar* texture_registrar_{};
  std::unique_ptr<flutter::MethodChannel<>> camera_channel_;
  int64_t camera_id_ = -1;
  std::string mImageFormatGroup;

  struct preview {
    bool is_initialized{};

    GLuint textureId{};
    // The id the texture registrar gave the texture named by |textureId|;
    // negative until it is registered.  It is not the GL name.
    int64_t registeredTextureId{-1};
    GLuint framebuffer{};
    GLsizei width, height;

    // The Surface Descriptor sent to Flutter when a texture frame is available.
    std::unique_ptr<flutter::GpuSurfaceTexture> gpu_surface_texture;
    // What the registrar was given; it keeps a pointer into it.
    std::unique_ptr<flutter::TextureVariant> texture_variant;
    FlutterDesktopGpuSurfaceDescriptor descriptor{};
  } mPreview{};
};
}  // namespace camera_plugin
#endif  // FLUTTER_PLUGIN_CAMERA_CONTEXT_H_
