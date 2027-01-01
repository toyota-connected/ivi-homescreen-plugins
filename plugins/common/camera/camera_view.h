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

#ifndef PLUGINS_COMMON_CAMERA_CAMERA_VIEW_H
#define PLUGINS_COMMON_CAMERA_CAMERA_VIEW_H

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <GLES2/gl2.h>

#include <flutter/texture_registrar.h>

#include "camera_modes.h"
#include "exposure.h"
#include "gl/gl_context.h"
#include "nv12.h"
#include "preview_gl.h"
#include "vk_preview.h"

namespace camera_plugin {

// A picture as a camera gives it, in the mode's format and size.
struct CameraPicture {
  // All of it, or NV12's Y rows, with the UV rows after them if there is no
  // |second|.  A stride of 0 is rows without padding.
  Plane first;
  std::optional<Plane> second;
  // Where |first| and |second| are, if in dma-bufs: |chroma_fd| is negative if
  // |second| is not.
  struct DmaBuf {
    int fd{-1};
    uint32_t offset{};
    int chroma_fd{-1};
    uint32_t chroma_offset{};
  };
  std::optional<DmaBuf> dmabuf;
  // When it was captured, in CLOCK_MONOTONIC's nanoseconds.
  int64_t time{};
  // What the camera tells of its exposure, if it does: the time times the gain,
  // in any unit, the gain in times the sensor's lowest, and whether it has
  // settled.
  std::optional<double> exposure;
  std::optional<double> gain;
  std::optional<bool> settled;
};

// What an app sees of a camera: its preview, in a Flutter texture, the
// pictures it takes, and its image stream.  A class for each way to reach a
// camera derives from it, and gives it the pictures as they come.
class CameraView {
 public:
  // Makes and registers the texture, on the platform thread.
  CameraView(flutter::TextureRegistrar* textures, const CameraMode& mode);
  // The camera must be stopped: a derived class does so in its destructor.
  virtual ~CameraView();
  CameraView(const CameraView&) = delete;
  CameraView& operator=(const CameraView&) = delete;

  // What the plugin knows the camera by.
  [[nodiscard]] virtual std::string camera_id() const = 0;
  // Starts the camera, again if it is running.  False if it cannot be tried:
  // how it went otherwise comes to |on_change|.
  virtual bool Start() = 0;
  // Returns once no more pictures come.  Nothing if it is not running.
  virtual void Stop() = 0;
  // Holds the preview where it is, and lets it go on.
  virtual void PauseStream() const = 0;
  virtual void ResumeStream() const = 0;

  /**
   * How a Start() went.  Called on the camera's thread: with null once the
   * first picture is up, and with the reason if there is none in ten seconds or
   * if the stream ends by itself, such as when the camera is unplugged. Nothing
   * more comes after a reason, or after Stop().
   * @param run  run() as it was after that Start().
   */
  std::function<void(int run, const char* error)> on_change;
  [[nodiscard]] int run() const { return run_; }
  // Whether the preview is up: a picture has come and the stream has not ended.
  [[nodiscard]] bool showing() const { return shown_ && !failed_; }

  /**
   * Get the Flutter texture ID associated with this stream.
   * Use this ID in Flutter's Texture() widget to display the camera feed.
   * It is the id the texture registrar returned, not the GL texture name,
   * and is negative if the registration failed.
   */
  [[nodiscard]] int64_t texture_id() const { return texture_id_; }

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
    // When it was captured, in CLOCK_MONOTONIC's nanoseconds.
    int64_t time{};
  };
  // Called on the camera's thread.
  std::function<void(I420Frame frame)> on_image_frame;
  // Whether on_image_frame is to be called: the pictures are converted for it.
  // Read on the camera's thread.
  std::function<bool()> wants_image_frames;

 protected:
  // Before the camera is started, and once it has stopped and no Show() runs.
  void Began();
  void Ended();
  // Ends a takeSettledPicture() under way, and waits for its thread.  Before
  // the camera is stopped.
  void EndPicture();

  // Shows |picture|, and gives it to the image stream.  On the camera's thread,
  // one at a time.  Reports the first one shown, or that none can be.
  void Show(const CameraPicture& picture);
  // To |on_change|, once for each Began().
  void ReportFailed(const char* why);

  // Whether pictures in dma-bufs are drawn where they are.  False from the
  // first that cannot be imported.
  [[nodiscard]] bool takes_dmabufs() const { return dmabuf_; }
  // Whether a picture has come since Began().
  [[nodiscard]] bool shown() const { return shown_; }
  [[nodiscard]] const CameraMode& mode() const { return mode_; }

 private:
  void ReportShown();
  // Gives a picture to |on_image_frame| if it is wanted: |nv12|, or YUY2 at
  // |data|, or what was decoded from MJPEG.
  void StreamImage(const uint8_t* data,
                   int stride,
                   const std::optional<Nv12Picture>& nv12,
                   int64_t time) const;
  // The preview as RGB, read back from its framebuffer.
  bool ReadPreview(std::vector<uint8_t>& rgb) const;

  flutter::TextureRegistrar* textures_{};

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

  // The picture on show, under |frame_mutex_|, and the one the camera's
  // thread is reading: YUY2 rows of width * 2 bytes, NV12 without padding, or
  // for MJPEG, RGB.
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
  std::shared_ptr<VkPreview> vk_preview_;
  // Registers |vk_preview_|'s images as the preview texture.
  void RegisterVulkanTexture();
  PreviewGl preview_gl_;

  // Runs frames until the exposure has settled, |least| at least, and gives
  // the last one's mean luma: empty if none came, or on Stop().
  std::optional<double> WaitForExposure(int least);
  void AddLuma(double luma, const CameraPicture& picture);
  // As exposed() tells.  Show() measures the frames until then.
  std::atomic<bool> exposed_{false};
  std::optional<std::string> SettledPicture(
      Flash flash,
      int rotation,
      const std::function<void(bool on)>& light);
  std::thread picture_thread_;
  std::atomic<bool> picture_busy_{false};
  // Whether Show() is to measure the frames.
  std::atomic<bool> measuring_{false};
  std::mutex luma_mutex_;
  std::condition_variable luma_changed_;
  // Under |luma_mutex_|.
  bool picture_ended_{false};
  plugin_common_camera::ExposureSettler settler_;
  int measured_{};
  double luma_{};
  std::optional<double> gain_;
  bool settled_{false};

  std::atomic<int> run_{0};
  std::atomic<bool> shown_{false};
  std::atomic<bool> failed_{false};
  // YUY2 and NV12 pictures are asked for in dma-bufs and drawn where they
  // are.  Set once the texture is made; false from the first that cannot be
  // imported.
  std::atomic<bool> dmabuf_{false};
};

}  // namespace camera_plugin

#endif  // PLUGINS_COMMON_CAMERA_CAMERA_VIEW_H
