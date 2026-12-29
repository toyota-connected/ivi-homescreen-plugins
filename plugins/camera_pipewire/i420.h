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

#ifndef PLUGINS_CAMERA_PIPEWIRE_I420_H
#define PLUGINS_CAMERA_PIPEWIRE_I420_H

#include <cstdint>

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

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_I420_H
