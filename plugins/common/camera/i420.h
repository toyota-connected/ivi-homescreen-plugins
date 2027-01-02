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

#ifndef PLUGINS_COMMON_CAMERA_I420_H
#define PLUGINS_COMMON_CAMERA_I420_H

#include <cstdint>
#include <vector>

namespace camera_plugin {

// Converts |width|x|height| RGB, 3 bytes a pixel with rows |rgb_stride| bytes
// apart, to I420 in BT.601 video range, as the cameras send YUY2.  Each U and
// V sample is the mean of the 2x2 pixels it covers; at an odd edge, of those
// there are.  |dst_y| takes |height| rows, |dst_u| and |dst_v| (height + 1) / 2
// rows of (width + 1) / 2 samples.
void RgbToI420(const uint8_t* rgb,
               int rgb_stride,
               int width,
               int height,
               uint8_t* dst_y,
               int y_stride,
               uint8_t* dst_u,
               int u_stride,
               uint8_t* dst_v,
               int v_stride);

// An I420 picture, with U and V in rows of (width + 1) / 2 samples.
struct I420Planes {
  const uint8_t* y;
  const uint8_t* u;
  const uint8_t* v;
  int y_stride;
  int u_stride;
  int v_stride;
};

// The picture as NV21, without padding: Y, then V and U by turns, a pair for
// each two pixels.
std::vector<uint8_t> I420ToNv21(const I420Planes& picture,
                                int width,
                                int height);

// The picture as BGRA, 4 bytes a pixel without padding, opaque.  |picture| is
// in BT.601 video range.
std::vector<uint8_t> I420ToBgra(const I420Planes& picture,
                                int width,
                                int height);

}  // namespace camera_plugin

#endif  // PLUGINS_COMMON_CAMERA_I420_H
