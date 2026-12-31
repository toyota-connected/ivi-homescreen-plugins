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

#include "camera_context.h"

#include "camera/exposure.h"

#include <cerrno>
#include <cstring>
#include <memory>
#include <utility>

#include <flutter/standard_message_codec.h>

#include <plugins/common/common.h>
#include <plugins/common/glib/user_files.h>

namespace camera_plugin {

using namespace plugin_common;

namespace {

// Frames to run at least before a picture with the flash on: exposure has
// to come down from where it was without it.
constexpr int kFlashMinFrames = 20;
constexpr int kJpegQuality = 90;

// The size asked for at each resolution preset; libcamera takes the nearest
// the camera has.
StillOptions PresetOptions(const std::string& preset) {
  StillOptions options;
  if (preset == "low") {
    options.width = 320;
    options.height = 240;
  } else if (preset == "medium") {
    options.width = 640;
    options.height = 480;
  } else if (preset == "veryHigh") {
    options.width = 1920;
    options.height = 1080;
  } else if (preset == "ultraHigh") {
    options.width = 3840;
    options.height = 2160;
  } else if (preset == "max") {
    // The camera's largest.
    options.width = 0;
    options.height = 0;
  } else {
    // "high", and the default.
    options.width = 1280;
    options.height = 720;
  }
  return options;
}

}  // namespace

std::optional<FlashMode> ParseFlashMode(const std::string& name) {
  if (name == "off") {
    return FlashMode::kOff;
  }
  if (name == "auto") {
    return FlashMode::kAuto;
  }
  if (name == "always") {
    return FlashMode::kAlways;
  }
  if (name == "torch") {
    return FlashMode::kTorch;
  }
  return std::nullopt;
}

CameraContext::CameraContext(StillCameraInfo info,
                             std::unique_ptr<StillCamera> still,
                             const std::string& resolution_preset,
                             std::optional<FlashLed> flash)
    : info_(std::move(info)),
      still_(std::move(still)),
      options_(PresetOptions(resolution_preset)),
      flash_(std::move(flash)) {
  ihs::log::debug(
      "[camera_plugin] camera {}: {}, rotation {}, {}x{}{}", info_.id,
      info_.lens_facing, info_.rotation, options_.width, options_.height,
      flash_ ? ", flash " + flash_->path().string() : std::string());
}

CameraContext::~CameraContext() {
  IHS_DEBUG("[camera_plugin] ~CameraContext()");
  // Not to hold the platform thread for a camera that gives no frames.
  if (still_) {
    still_->Cancel();
  }
  if (capture_thread_.joinable()) {
    capture_thread_.join();
  }
  if (flash_ && flash_mode_ == FlashMode::kTorch) {
    flash_->Set(false);
  }
  // The preview texture: its GL objects and its registration.
  if (texture_registrar_ != nullptr) {
    if (mPreview.textureId != 0 || mPreview.framebuffer != 0) {
      // Without a context (the shell is shutting down) they go with it.
      if (texture_registrar_->TextureMakeCurrent()) {
        glDeleteFramebuffers(1, &mPreview.framebuffer);
        glDeleteTextures(1, &mPreview.textureId);
        texture_registrar_->TextureClearCurrent();
      }
    }
    if (mPreview.registeredTextureId >= 0) {
      texture_registrar_->UnregisterTexture(mPreview.registeredTextureId);
    }
  }
}

bool CameraContext::SetFlashMode(const FlashMode mode, std::string* error) {
  if (!flash_ && mode != FlashMode::kOff) {
    *error = "This camera has no flash.";
    return false;
  }
  if (flash_ && !flash_->Set(mode == FlashMode::kTorch)) {
    *error = "The flash LED could not be set.";
    return false;
  }
  flash_mode_ = mode;
  return true;
}

bool CameraContext::TakePicture(const DeviceOrientation device,
                                PictureDone done,
                                std::string* error) {
  if (capturing_.exchange(true)) {
    *error = "A picture is being taken already.";
    return false;
  }
  if (capture_thread_.joinable()) {
    capture_thread_.join();
  }
  capture_thread_ =
      std::thread([this, orientation = locked_orientation_.value_or(device),
                   mode = flash_mode_.load(), done = std::move(done)] {
        PictureResult result = Capture(orientation, mode);
        capturing_ = false;
        done(std::move(result));
      });
  return true;
}

void CameraContext::LightFlash(const bool on) {
  // Off after a picture unless the torch is on, even if it was set during
  // the picture.
  flash_->Set(on || flash_mode_ == FlashMode::kTorch);
}

CameraContext::PictureResult CameraContext::Capture(
    const DeviceOrientation orientation,
    const FlashMode mode) {
  PictureResult result;
  std::optional<StillFrame> frame;
  if (mode == FlashMode::kAlways && flash_) {
    StillOptions lit = options_;
    lit.min_frames = std::max(lit.min_frames, kFlashMinFrames);
    LightFlash(true);
    frame = still_->Capture(lit, &result.error);
    LightFlash(false);
  } else {
    frame = still_->Capture(options_, &result.error);
    if (frame && mode == FlashMode::kAuto && flash_) {
      const double luma = LumaMean(*frame);
      const bool dark = plugin_common_camera::IsDark(luma, frame->gain);
      ihs::log::debug("[camera_plugin] luma {:.1f}, gain {:.1f}: {}", luma,
                      frame->gain.value_or(0.0),
                      dark ? "dark, again with the flash" : "no flash");
      if (dark) {
        StillOptions lit = options_;
        lit.min_frames = std::max(lit.min_frames, kFlashMinFrames);
        LightFlash(true);
        std::string lit_error;
        if (auto again = still_->Capture(lit, &lit_error)) {
          frame = std::move(again);
        } else {
          ihs::log::warn("[camera_plugin] picture with the flash: {}",
                         lit_error);
        }
        LightFlash(false);
      }
    }
  }
  if (!frame) {
    return result;
  }
  // What libcamera left to turn, and the device's turn.
  const int rotation = plugin_common_camera::PictureRotation(
      frame->rotation, info_.lens_facing == "front", orientation);

  const auto directory =
      plugin_common_glib::UserDirectory(G_USER_DIRECTORY_PICTURES);
  std::error_code file_error;
  auto file = plugin_common_glib::CreateUserFile(
      directory, "PhotoCapture_" + TimeTools::GetCurrentTimeString(), "jpg",
      file_error);
  if (!file) {
    result.error = "Cannot create a file in " + directory.string() + ": " +
                   file_error.message();
    return result;
  }
  std::FILE* out = fdopen(file->fd(), "wb");
  if (out == nullptr) {
    result.error = std::string("fdopen: ") + std::strerror(errno);
    file->Discard();
    return result;
  }
  file->Release();  // |out| owns the descriptor now.
  bool saved =
      WritePictureJpeg(out, *frame, rotation, kJpegQuality, &result.error);
  if (std::fclose(out) != 0 && saved) {
    saved = false;
    result.error = "The picture could not be written.";
  }
  if (!saved) {
    file->Discard();
    return result;
  }
  ihs::log::debug("[camera_plugin] picture {}x{}, turned {}, saved to {}",
                  frame->width, frame->height, rotation, file->path().string());
  result.path = file->path().string();
  return result;
}

std::string CameraContext::Initialize(
    flutter::PluginRegistrar* plugin_registrar,
    int64_t camera_id,
    const std::string& image_format_group) {
  if (mPreview.is_initialized) {
    return {};
  }

  std::string channel_name =
      std::string("flutter.io/cameraPlugin/camera") + std::to_string(camera_id);

  camera_channel_ = std::make_unique<flutter::MethodChannel<>>(
      plugin_registrar->messenger(), channel_name,
      &flutter::StandardMethodCodec::GetInstance());

  camera_id_ = camera_id;
  texture_registrar_ = plugin_registrar->texture_registrar();
  mImageFormatGroup.assign(image_format_group);
  ihs::log::debug(
      "[camera_plugin] Initialize: cameraId: {}, imageFormatGroup: [{}]",
      camera_id, mImageFormatGroup);

  mPreview.width = 640;
  mPreview.height = 480;

  /// Setup GL Texture 2D
  texture_registrar_->TextureMakeCurrent();
  glGenFramebuffers(1, &mPreview.framebuffer);
  glBindFramebuffer(GL_FRAMEBUFFER, mPreview.framebuffer);

  glGenTextures(1, &mPreview.textureId);
  glClearColor(1.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  glBindTexture(GL_TEXTURE_2D, mPreview.textureId);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, mPreview.width, mPreview.height, 0,
               GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
  glBindTexture(GL_TEXTURE_2D, 0);

  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                         mPreview.textureId, 0);

  if (auto status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
      status != GL_FRAMEBUFFER_COMPLETE) {
    ihs::log::error("[camera_plugin] FramebufferStatus: 0x{:X}", status);
  }

  glFinish();

  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  texture_registrar_->TextureClearCurrent();

  mPreview.descriptor = {
      .struct_size = sizeof(FlutterDesktopGpuSurfaceDescriptor),
      .handle = &mPreview.textureId,
      .width = static_cast<size_t>(mPreview.width),
      .height = static_cast<size_t>(mPreview.height),
      .visible_width = static_cast<size_t>(mPreview.width),
      .visible_height = static_cast<size_t>(mPreview.height),
      .format = kFlutterDesktopPixelFormatRGBA8888,
      .release_callback = [](void* /* release_context */) {},
      .release_context = this,
  };

  mPreview.gpu_surface_texture = std::make_unique<flutter::GpuSurfaceTexture>(
      kFlutterDesktopGpuSurfaceTypeGlTexture2D,
      [&](size_t /* width */,
          size_t /* height */) -> const FlutterDesktopGpuSurfaceDescriptor* {
        return &mPreview.descriptor;
      });

  // A member: the registrar keeps a pointer into the variant.
  mPreview.texture_variant =
      std::make_unique<flutter::TextureVariant>(*mPreview.gpu_surface_texture);
  mPreview.registeredTextureId =
      texture_registrar_->RegisterTexture(mPreview.texture_variant.get());
  if (mPreview.registeredTextureId < 0) {
    ihs::log::error("[camera_plugin] texture registration failed");
  } else {
    texture_registrar_->MarkTextureFrameAvailable(mPreview.registeredTextureId);
  }

  const std::string exposure_mode("auto");
  constexpr bool exposure_point_supported{};
  const std::string focusMode("locked");
  bool focus_point_supported{};

  camera_channel_->InvokeMethod(
      "initialized",
      std::make_unique<flutter::EncodableValue>(
          flutter::EncodableValue(flutter::EncodableMap(
              {{flutter::EncodableValue("cameraId"),
                flutter::EncodableValue(camera_id)},
               {flutter::EncodableValue("previewWidth"),
                flutter::EncodableValue(static_cast<double>(mPreview.width))},
               {flutter::EncodableValue("previewHeight"),
                flutter::EncodableValue(static_cast<double>(mPreview.height))},
               {flutter::EncodableValue("exposureMode"),
                flutter::EncodableValue(exposure_mode.c_str())},
               {flutter::EncodableValue("exposurePointSupported"),
                flutter::EncodableValue(exposure_point_supported)},
               {flutter::EncodableValue("focusMode"),
                flutter::EncodableValue(focusMode.c_str())},
               {flutter::EncodableValue("focusPointSupported"),
                flutter::EncodableValue(focus_point_supported)}}))));

  mPreview.is_initialized = true;

  return channel_name;
}

}  // namespace camera_plugin