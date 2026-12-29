/*
 * Copyright 2020-2026 Toyota Connected North America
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

#include "i420.h"

#include <cstddef>

namespace camera_plugin {

namespace {

// BT.601 video range, in 8.8 fixed point.
uint8_t Luma(int r, int g, int b) {
  return static_cast<uint8_t>(((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
}

uint8_t Cb(int r, int g, int b) {
  return static_cast<uint8_t>(((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128);
}

uint8_t Cr(int r, int g, int b) {
  return static_cast<uint8_t>(((112 * r - 94 * g - 18 * b + 128) >> 8) + 128);
}

}  // namespace

void RgbToI420(const uint8_t* rgb,
               const int rgb_stride,
               const int width,
               const int height,
               uint8_t* dst_y,
               const int y_stride,
               uint8_t* dst_u,
               const int u_stride,
               uint8_t* dst_v,
               const int v_stride) {
  for (int j = 0; j < height; ++j) {
    const uint8_t* src = rgb + static_cast<ptrdiff_t>(j) * rgb_stride;
    uint8_t* y = dst_y + static_cast<ptrdiff_t>(j) * y_stride;
    for (int i = 0; i < width; ++i) {
      y[i] = Luma(src[i * 3], src[i * 3 + 1], src[i * 3 + 2]);
    }
  }
  for (int j = 0; j < height; j += 2) {
    const int rows = j + 1 < height ? 2 : 1;
    uint8_t* u = dst_u + static_cast<ptrdiff_t>(j / 2) * u_stride;
    uint8_t* v = dst_v + static_cast<ptrdiff_t>(j / 2) * v_stride;
    for (int i = 0; i < width; i += 2) {
      const int columns = i + 1 < width ? 2 : 1;
      int r = 0;
      int g = 0;
      int b = 0;
      for (int dy = 0; dy < rows; ++dy) {
        const uint8_t* src =
            rgb + static_cast<ptrdiff_t>(j + dy) * rgb_stride + i * 3;
        for (int dx = 0; dx < columns; ++dx) {
          r += src[dx * 3];
          g += src[dx * 3 + 1];
          b += src[dx * 3 + 2];
        }
      }
      const int n = rows * columns;
      r = (r + n / 2) / n;
      g = (g + n / 2) / n;
      b = (b + n / 2) / n;
      u[i / 2] = Cb(r, g, b);
      v[i / 2] = Cr(r, g, b);
    }
  }
}

}  // namespace camera_plugin
