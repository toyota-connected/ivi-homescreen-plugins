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

#include "picture_rgb.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>

namespace camera_plugin {

namespace {

uint8_t ToByte(const float value) {
  return static_cast<uint8_t>(
      std::lround(std::clamp(value, 0.0f, 1.0f) * 255.0f));
}

}  // namespace

std::array<uint8_t, 3> YuvToRgb(const uint8_t y,
                                const uint8_t u,
                                const uint8_t v) {
  const float c = static_cast<float>(y) / 255.0f - 16.0f / 255.0f;
  const float d = static_cast<float>(u) / 255.0f - 128.0f / 255.0f;
  const float e = static_cast<float>(v) / 255.0f - 128.0f / 255.0f;
  return {ToByte(1.164f * c + 1.596f * e),
          ToByte(1.164f * c - 0.392f * d - 0.813f * e),
          ToByte(1.164f * c + 2.017f * d)};
}

void PictureToRgb(const CameraFormat format,
                  const uint8_t* picture,
                  const int width,
                  const int height,
                  uint8_t* rgb) {
  const auto w = static_cast<size_t>(width);
  const auto h = static_cast<size_t>(height);
  const auto put = [rgb, w](const size_t x, const size_t y,
                            const std::array<uint8_t, 3>& pixel) {
    std::memcpy(rgb + (y * w + x) * 3, pixel.data(), 3);
  };
  switch (format) {
    case CameraFormat::kYuy2:
      for (size_t y = 0; y < h; ++y) {
        for (size_t x = 0; x < w; ++x) {
          // Y0 U Y1 V for each pair of pixels.
          const uint8_t* pair = picture + y * w * 2 + (x & ~size_t{1}) * 2;
          put(x, y, YuvToRgb(pair[(x & 1) * 2], pair[1], pair[3]));
        }
      }
      break;
    case CameraFormat::kNv12: {
      // U and V for each pair of columns: one byte more than a Y row for an
      // odd width, as CopyNv12 leaves them.
      const size_t chroma_row = (w + 1) / 2 * 2;
      const uint8_t* chroma = picture + w * h;
      for (size_t y = 0; y < h; ++y) {
        for (size_t x = 0; x < w; ++x) {
          const uint8_t* uv = chroma + (y / 2) * chroma_row + (x & ~size_t{1});
          put(x, y, YuvToRgb(picture[y * w + x], uv[0], uv[1]));
        }
      }
      break;
    }
    case CameraFormat::kMjpeg:
      std::memcpy(rgb, picture, w * h * 3);
      break;
  }
}

std::vector<uint8_t> TurnRgb(std::vector<uint8_t> rgb,
                             const int width,
                             const int height,
                             const int rotation) {
  if (rotation != 90 && rotation != 180 && rotation != 270) {
    return rgb;
  }
  const auto w = static_cast<size_t>(width);
  const auto h = static_cast<size_t>(height);
  std::vector<uint8_t> out(rgb.size());
  uint8_t* to = out.data();
  const size_t rows = rotation == 180 ? h : w;
  const size_t columns = rotation == 180 ? w : h;
  for (size_t y = 0; y < rows; ++y) {
    for (size_t x = 0; x < columns; ++x) {
      // The pixel that comes to (x, y).
      size_t from_x = w - 1 - x;
      size_t from_y = h - 1 - y;
      if (rotation == 90) {
        from_x = w - 1 - y;
        from_y = x;
      } else if (rotation == 270) {
        from_x = y;
        from_y = h - 1 - x;
      }
      const uint8_t* from = rgb.data() + (from_y * w + from_x) * 3;
      *to++ = from[0];
      *to++ = from[1];
      *to++ = from[2];
    }
  }
  return out;
}

}  // namespace camera_plugin
