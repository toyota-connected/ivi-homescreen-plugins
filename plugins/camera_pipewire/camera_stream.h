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

#ifndef PLUGINS_CAMERA_PIPEWIRE_CAMERASTREAM_H
#define PLUGINS_CAMERA_PIPEWIRE_CAMERASTREAM_H

#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <GLES2/gl2.h>

#include <flutter/plugin_registrar_homescreen.h>
#include <flutter/texture_registrar.h>
#include <pipewire/pipewire.h>

#include "camera/camera_modes.h"
#include "camera/exposure.h"
#include "camera/preview_gl.h"
#include "camera/vk_preview.h"
#include "gl/gl_context.h"

/**
 * CameraStream manages a single PipeWire camera stream and its Flutter
 * texture.
 */
class camera_stream {
 public:
  /**
   * Create a new CameraStream.
   * @param plugin_registrar  A Flutter TextureRegistrar used to create and
   * update a Flutter texture.
   * @param camera_id The id of the camera
   * @param mode      What to ask the camera for.
   */
  camera_stream(flutter::PluginRegistrarDesktop* plugin_registrar,
                std::string camera_id,
                const CameraMode& mode);

  /**
   * Destructor. Automatically stops the camera stream if running.
   */
  ~camera_stream();

  /**
   * Start capturing from the given PipeWire node ID (camera).
   * @param camera_id  The PipeWire node ID to capture from (e.g. "42").
   * @return true if successful, false otherwise.
   */
  bool Start(const std::string& camera_id);

  /**
   * How a Start() went.  Called on PipeWire's thread: with null once the first
   * picture is up, and with the reason if there is none in ten seconds or if
   * the stream ends by itself, such as when the camera is unplugged.  Nothing
   * more comes after a reason, or after Stop().
   * @param run  run() as it was after that Start().
   */
  std::function<void(int run, const char* error)> on_change;
  [[nodiscard]] int run() const { return run_; }
  // Whether the preview is up: a picture has come and the stream has not ended.
  [[nodiscard]] bool showing() const { return shown_ && !failed_; }

  /**
   * Stop capturing if the stream is running.
   */
  void Stop();

  void PauseStream() const;
  void ResumeStream() const;
  /**
   * Get the Flutter texture ID associated with this stream.
   * Use this ID in Flutter's Texture() widget to display the camera feed.
   * It is the id the texture registrar returned, not the GL texture name,
   * and is negative if the registration failed.
   */
  [[nodiscard]] int64_t texture_id() const { return texture_id_; }

  [[nodiscard]] std::string camera_id() const { return camera_id_; }
  [[nodiscard]] int camera_width() const { return width_; }
  [[nodiscard]] int camera_height() const { return height_; }
  // In frames a second: 0 if the camera does not say.
  [[nodiscard]] double rate() const {
    return mode_.rate ? mode_.rate->value() : 0.0;
  }
  // Saves the current frame as a JPEG in the user's Pictures directory and
  // returns its path, or nullopt, after logging, if it could not be saved.
  // It is turned |rotation| degrees counterclockwise first: 0, 90, 180 or 270.
  [[nodiscard]] std::optional<std::string> takePicture(int rotation) const;
  // kAuto lights it where it is dark.
  enum class Flash { kOff, kAuto, kAlways };
  // Takes a picture once the exposure has settled.  With the flash, |light| is
  // called with true before and with false after.  The frames go on meanwhile,
  // so this returns at once, and |done| gets what takePicture gives, on a
  // thread of its own.  Stop() ends it, with no picture.  One at a time.
  void takeSettledPicture(Flash flash,
                          int rotation,
                          std::function<void(bool on)> light,
                          std::function<void(std::optional<std::string>)> done);
  [[nodiscard]] bool taking_picture() const { return picture_busy_; }
  // Whether the exposure has settled since the stream started, or was waited
  // for: a picture without the flash need not wait.
  [[nodiscard]] bool exposed() const { return exposed_; }

  // A picture for the image stream, in I420.
  struct I420Frame {
    int width{};
    int height{};
    int y_stride{};
    int u_stride{};
    int v_stride{};
    // |height| rows of Y, and (height + 1) / 2 rows of U and of V.
    std::vector<uint8_t> y;
    std::vector<uint8_t> u;
    std::vector<uint8_t> v;
    // When PipeWire had it, in CLOCK_MONOTONIC's nanoseconds.
    int64_t time{};
  };
  // Called on PipeWire's thread.
  std::function<void(I420Frame frame)> on_image_frame;
  // Whether on_image_frame is to be called: the pictures are converted for it.
  // Read on PipeWire's thread.
  std::function<bool()> wants_image_frames;

 private:
  // The preview as RGB, read back from its framebuffer.
  bool ReadPreview(std::vector<uint8_t>& rgb) const;
  // PipeWire objects
  flutter::PluginRegistrarDesktop* registrar_{};

  pw_stream* pw_stream_ = nullptr;

  // The listener hook must stay in scope; never store it on the stack.
  spa_hook stream_listener_{};

  // The GL texture the frames are uploaded to, and the id the texture
  // registrar gave it.  The two are different numbers.
  GLuint gl_texture_{};
  int64_t texture_id_{-1};
  // What the registrar was given; it keeps a pointer into it.
  std::shared_ptr<flutter::TextureVariant> texture_variant_;

  void ReleaseTexture();
  GLuint framebuffer_{};

  std::unique_ptr<flutter::GpuSurfaceTexture> gpu_surface_texture;
  FlutterDesktopGpuSurfaceDescriptor descriptor{};

  // The picture on show, under |frame_mutex_|, and the one PipeWire's thread
  // is reading: YUY2 rows of width * 2 bytes, NV12 without padding, or for
  // MJPEG, RGB.
  std::unique_ptr<uint8_t[]> decoded_buffer_;
  std::unique_ptr<uint8_t[]> next_buffer_;
  mutable std::mutex frame_mutex_;
  // Whether |decoded_buffer_| has the picture on show: not when the Vulkan
  // preview drew it from the camera's dma-buf.  Under |frame_mutex_|.
  bool kept_{false};
  // takePicture, where no picture is kept, asks for the next one to be, and
  // waits on |kept_changed_|.  Under |frame_mutex_|.
  mutable bool keep_next_{false};
  mutable std::condition_variable kept_changed_;
  std::atomic<bool> new_frame_available_{false};

  const CameraMode mode_;
  const int width_;
  const int height_;
  // Draws the pictures into |gl_texture_|, with the texture context current.
  // The GL context the preview is made, drawn and read back in: its own where
  // the shell allows it.  Made in the constructor, on the platform thread.
  std::unique_ptr<plugin_common::GlContext> gl_;
  // On a Vulkan backend, in place of the GL objects: the preview as VkImage
  // textures.  Shared with the unregistration's completion, which keeps it
  // until the engine has let go of every image.
  std::shared_ptr<camera_plugin::VkPreview> vk_preview_;
  // Registers |vk_preview_|'s images as the preview texture.
  void RegisterVulkanTexture();
  PreviewGl preview_gl_;

  // Private methods
  void HandleProcess();
  // When PipeWire had the picture being handled, in CLOCK_MONOTONIC's
  // nanoseconds.
  int64_t FrameTime();
  int64_t cycle_time_{};

  // Runs frames until the exposure has settled, |least| at least, and gives
  // the last one's mean luma: empty if none came, or on Stop().
  std::optional<double> WaitForExposure(int least);
  void AddLuma(double luma);
  // As exposed() tells.  HandleProcess measures the frames until then.
  std::atomic<bool> exposed_{false};
  std::optional<std::string> SettledPicture(
      Flash flash,
      int rotation,
      const std::function<void(bool on)>& light);
  // Ends such a picture under way, and waits for its thread.
  void EndPicture();
  std::thread picture_thread_;
  std::atomic<bool> picture_busy_{false};
  // Whether HandleProcess is to measure the frames.
  std::atomic<bool> measuring_{false};
  std::mutex luma_mutex_;
  std::condition_variable luma_changed_;
  // Under |luma_mutex_|.
  bool picture_ended_{false};
  plugin_common_camera::ExposureSettler settler_;
  int measured_{};
  double luma_{};
  bool settled_{false};

  // Camera name
  std::string camera_id_;
  // PipeWire callbacks (static => dispatch to instance)
  static void OnStreamStateChanged(void* data,
                                   pw_stream_state old_state,
                                   pw_stream_state new_state,
                                   const char* error);
  static void OnStreamParamChanged(void* data,
                                   uint32_t id,
                                   const spa_pod* param);
  static void OnStreamProcess(void* data);
  static void OnStartTimeout(void* data, uint64_t expirations);

  static constexpr int kStartTimeoutSeconds = 10;
  void ReportShown();
  void ReportFailed(const char* why);
  spa_source* start_timer_ = nullptr;
  std::atomic<int> run_{0};
  std::atomic<bool> shown_{false};
  std::atomic<bool> failed_{false};
  // YUY2 and NV12 pictures are asked for in dma-bufs and drawn where they
  // are.  Set once the texture is made; false from the first that cannot be
  // imported.
  std::atomic<bool> dmabuf_{false};
  // The type of the last frame's memory, logged when it changes.  PipeWire's
  // thread only.
  uint32_t data_type_{SPA_ID_INVALID};
};

#endif  // PLUGINS_CAMERA_PIPEWIRE_CAMERASTREAM_H
