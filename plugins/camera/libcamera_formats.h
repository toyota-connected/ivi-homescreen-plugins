/*
 * Copyright 2026 Toyota Connected North America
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

#ifndef PLUGINS_CAMERA_LIBCAMERA_FORMATS_H_
#define PLUGINS_CAMERA_LIBCAMERA_FORMATS_H_

// For the files that use libcamera's own types only.

#include <array>
#include <memory>

#include <libcamera/libcamera.h>

#include "camera/camera_modes.h"

namespace camera_plugin {

struct FormatPair {
  CameraFormat format;
  libcamera::PixelFormat pixel;
};

inline std::array<FormatPair, 3> Formats() {
  return {{{CameraFormat::kYuy2, libcamera::formats::YUYV},
           {CameraFormat::kNv12, libcamera::formats::NV12},
           {CameraFormat::kMjpeg, libcamera::formats::MJPEG}}};
}

// A configuration for |mode|, as near as |camera| comes: its size may be
// another.  Null if it does not give the format.  The camera need not be
// acquired.
std::unique_ptr<libcamera::CameraConfiguration> Configure(
    libcamera::Camera& camera,
    const CameraMode& mode);

// |camera|'s V4L2 devices, for the caller to close.
std::vector<int> OpenDevices(const libcamera::Camera& camera);

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_LIBCAMERA_FORMATS_H_
