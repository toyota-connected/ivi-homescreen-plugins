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

#include <memory>
#include <sstream>

#include <flutter/event_channel.h>
#include <flutter/event_stream_handler_functions.h>
#include <flutter/standard_message_codec.h>

#include <libcamera/control_ids.h>
#include <libcamera/property_ids.h>

#include <utility>

#include <plugins/common/common.h>

#include "glib/user_files.h"

namespace camera_plugin {

static constexpr char kPictureCaptureExtension[] = "jpeg";
static constexpr char kVideoCaptureExtension[] = "mp4";

using namespace plugin_common;

CameraContext::CameraContext(std::string cameraName,
                             std::string resolutionPreset,
                             const int64_t fps,
                             const int64_t videoBitrate,
                             const int64_t audioBitrate,
                             const bool enableAudio,
                             std::shared_ptr<libcamera::Camera> camera)
    : mCameraName(std::move(cameraName)),
      mResolutionPreset(std::move(resolutionPreset)),
      mFps(fps),
      mVideoBitrate(videoBitrate),
      mAudioBitrate(audioBitrate),
      mEnableAudio(enableAudio),
      mCamera(std::move(camera)),
      mPreview() {
  ihs::log::debug("[camera_plugin]");
  ihs::log::debug("\tcameraName: [{}]", mCameraName);
  ihs::log::debug("\tresolutionPreset: [{}]", mResolutionPreset);
  ihs::log::debug("\tfps: [{}]", mFps);
  ihs::log::debug("\tvideoBitrate: [{}]", mVideoBitrate);
  ihs::log::debug("\taudioBitrate: [{}]", mAudioBitrate);
  ihs::log::debug("\tenableAudio: [{}]", mEnableAudio);
  mCameraState = CAM_STATE_AVAILABLE;
  if (auto res = mCamera->acquire(); res == 0) {
    if (mCameraState == CAM_STATE_AVAILABLE) {
      mCameraState = CAM_STATE_ACQUIRED;
    }
  } else {
    ihs::log::error("[camera_plugin] Failed to acquire camera: {}", res);
  }

  ihs::log::debug("[camera_plugin] Controls:");
  for (const auto& [id, info] : mCamera->controls()) {
    ihs::log::debug("\t[{}] {}", id->name(), info.toString());
  }

  ihs::log::debug("[camera_plugin] Properties:");
  for (const auto& [key, value] : mCamera->properties()) {
    const auto* id = libcamera::properties::properties.at(key);
    ihs::log::debug("\t[{}] {}", id->name(), value.toString());
  }
}

CameraContext::~CameraContext() {
  IHS_DEBUG("[camera_plugin] ~CameraContext()");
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
  if (mCamera) {
    mCamera->release();
  }
  mCameraState = CAM_STATE_AVAILABLE;
}

void CameraContext::setCamera(std::shared_ptr<libcamera::Camera> camera) {
  mCamera = std::move(camera);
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

  auto props = mCamera->properties();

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

// These name the file a capture would go to.  This plugin does not write
// captures yet, so nothing is created here.
std::optional<std::string> CameraContext::GetFilePathForPicture() {
  auto path = plugin_common_glib::UserDirectory(G_USER_DIRECTORY_PICTURES);
  path /= "PhotoCapture_" + TimeTools::GetCurrentTimeString() + "." +
          kPictureCaptureExtension;
  return path;
}

std::optional<std::string> CameraContext::GetFilePathForVideo() {
  auto path = plugin_common_glib::UserDirectory(G_USER_DIRECTORY_VIDEOS);
  path /= "VideoCapture_" + TimeTools::GetCurrentTimeString() + "." +
          kVideoCaptureExtension;
  return path;
}

std::string CameraContext::takePicture() {
  if (auto filename = GetFilePathForPicture(); filename.has_value()) {
    return filename.value();
  }
  return {};
}

void CameraContext::startVideoRecording(bool /* enableStream */) {
  IHS_DEBUG("[camera_plugin] startVideoRecording");
}

void CameraContext::pauseVideoRecording() {
  IHS_DEBUG("[camera_plugin] pauseVideoRecording");
}

void CameraContext::resumeVideoRecording() {
  IHS_DEBUG("[camera_plugin] resumeVideoRecording");
}

std::string CameraContext::stopVideoRecording() {
  if (auto filename = GetFilePathForVideo(); filename.has_value()) {
    IHS_DEBUG("[camera_plugin] stopVideoRecording: [{}]", filename.value());
    return filename.value();
  }
  IHS_DEBUG("[camera_plugin] stopVideoRecording: []");
  return {};
}

}  // namespace camera_plugin