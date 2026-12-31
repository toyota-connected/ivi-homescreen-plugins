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

#include "picture.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <csetjmp>
#include <cstdint>
#include <vector>

#include <jpeglib.h>

namespace camera_plugin {

namespace {

struct JpegError {
  jpeg_error_mgr mgr;
  std::jmp_buf jump;
  char message[JMSG_LENGTH_MAX];
};

[[noreturn]] void OnJpegError(j_common_ptr cinfo) {
  auto* error = reinterpret_cast<JpegError*>(cinfo->err);
  (*cinfo->err->format_message)(cinfo, error->message);
  std::longjmp(error->jump, 1);  // NOLINT(cert-err52-cpp)
}

int Normalized(const int degrees) {
  return ((degrees % 360) + 360) % 360;
}

}  // namespace

std::optional<DeviceOrientation> ParseDeviceOrientation(
    const std::string_view name) {
  if (name == "portraitUp") {
    return DeviceOrientation::kPortraitUp;
  }
  if (name == "landscapeLeft") {
    return DeviceOrientation::kLandscapeLeft;
  }
  if (name == "portraitDown") {
    return DeviceOrientation::kPortraitDown;
  }
  if (name == "landscapeRight") {
    return DeviceOrientation::kLandscapeRight;
  }
  return std::nullopt;
}

const char* DeviceOrientationName(const DeviceOrientation orientation) {
  switch (orientation) {
    case DeviceOrientation::kLandscapeLeft:
      return "landscapeLeft";
    case DeviceOrientation::kPortraitDown:
      return "portraitDown";
    case DeviceOrientation::kLandscapeRight:
      return "landscapeRight";
    case DeviceOrientation::kPortraitUp:
    default:
      return "portraitUp";
  }
}

int ClockwiseDegrees(const DeviceOrientation orientation) {
  switch (orientation) {
    case DeviceOrientation::kLandscapeLeft:
      return 270;
    case DeviceOrientation::kPortraitDown:
      return 180;
    case DeviceOrientation::kLandscapeRight:
      return 90;
    case DeviceOrientation::kPortraitUp:
    default:
      return 0;
  }
}

int PictureRotation(const int sensor_rotation,
                    const bool front,
                    const DeviceOrientation orientation) {
  // A device turned clockwise turns a back camera's view counterclockwise,
  // which a clockwise turn of the picture undoes.
  const int device = ClockwiseDegrees(orientation);
  return Normalized(front ? sensor_rotation + device
                          : sensor_rotation - device);
}

int SensorOrientation(const int sensor_rotation) {
  return Normalized(-sensor_rotation);
}

bool IsDark(const double luma, const std::optional<double> gain) {
  constexpr double kDarkLuma = 50.0;
  constexpr double kRaisedGain = 4.0;
  constexpr double kDarkLumaAlone = 35.0;
  return gain ? luma < kDarkLuma && *gain >= kRaisedGain
              : luma < kDarkLumaAlone;
}

double LumaMean(const StillFrame& frame) {
  if (frame.y.empty()) {
    return 0.0;
  }
  uint64_t sum = 0;
  for (const uint8_t value : frame.y) {
    sum += value;
  }
  return static_cast<double>(sum) / static_cast<double>(frame.y.size());
}

bool WritePictureJpeg(std::FILE* out,
                      const StillFrame& frame,
                      const int rotation,
                      const int quality,
                      std::string* error) {
  const uint32_t w = frame.width;
  const uint32_t h = frame.height;
  if (w < 2 || h < 2 || frame.y.size() < static_cast<size_t>(w) * h ||
      frame.uv.size() < static_cast<size_t>(w) * (h / 2)) {
    *error = "The picture is empty.";
    return false;
  }
  const int turn = Normalized(rotation);
  const bool sideways = turn == 90 || turn == 270;
  const uint32_t out_w = sideways ? h : w;
  const uint32_t out_h = sideways ? w : h;

  jpeg_compress_struct cinfo{};
  JpegError jerr{};
  cinfo.err = jpeg_std_error(&jerr.mgr);
  jerr.mgr.error_exit = OnJpegError;
  // Out here, so that longjmp leaves it as it was.
  std::vector<JSAMPLE> row(static_cast<size_t>(out_w) * 3);
  if (setjmp(jerr.jump) != 0) {  // NOLINT(cert-err52-cpp)
    jpeg_destroy_compress(&cinfo);
    *error = jerr.message;
    return false;
  }
  jpeg_create_compress(&cinfo);
  jpeg_stdio_dest(&cinfo, out);
  cinfo.image_width = out_w;
  cinfo.image_height = out_h;
  cinfo.input_components = 3;
  // Rows of Y, Cb and Cr: no color conversion.
  cinfo.in_color_space = JCS_YCbCr;
  jpeg_set_defaults(&cinfo);
  jpeg_set_quality(&cinfo, quality, TRUE);
  jpeg_start_compress(&cinfo, TRUE);

  // JPEG is full range: a limited-range picture's Y 16 to 235 and chroma 16
  // to 240 are spread out.
  std::array<JSAMPLE, 256> luma{};
  std::array<JSAMPLE, 256> chroma{};
  for (size_t i = 0; i < luma.size(); ++i) {
    const int v = static_cast<int>(i);
    if (frame.full_range) {
      luma[i] = static_cast<JSAMPLE>(v);
      chroma[i] = static_cast<JSAMPLE>(v);
    } else {
      luma[i] = static_cast<JSAMPLE>(
          std::clamp((((v - 16) * 255) + 109) / 219, 0, 255));
      chroma[i] = static_cast<JSAMPLE>(std::clamp(
          128 + static_cast<int>(std::lround((v - 128) * 255.0 / 224.0)), 0,
          255));
    }
  }
  const uint32_t chroma_rows = h / 2;
  while (cinfo.next_scanline < out_h) {
    const uint32_t oy = cinfo.next_scanline;
    for (uint32_t ox = 0; ox < out_w; ++ox) {
      // The source pixel, turning the picture counterclockwise.
      uint32_t x = ox;
      uint32_t y = oy;
      if (turn == 90) {
        x = w - 1 - oy;
        y = ox;
      } else if (turn == 180) {
        x = w - 1 - ox;
        y = h - 1 - oy;
      } else if (turn == 270) {
        x = oy;
        y = h - 1 - ox;
      }
      const uint32_t cy = std::min(y / 2, chroma_rows - 1);
      const size_t c = static_cast<size_t>(cy) * w + (x & ~1U);
      JSAMPLE* p = &row[static_cast<size_t>(ox) * 3];
      p[0] = luma[frame.y[static_cast<size_t>(y) * w + x]];
      p[1] = chroma[frame.uv[c]];
      p[2] = chroma[frame.uv[c + 1]];
    }
    JSAMPROW rows[1] = {row.data()};
    jpeg_write_scanlines(&cinfo, rows, 1);
  }
  jpeg_finish_compress(&cinfo);
  jpeg_destroy_compress(&cinfo);
  return true;
}

}  // namespace camera_plugin
