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

#ifndef PLUGINS_CAMERA_PIPEWIRE_PICTURE_RGB_H
#define PLUGINS_CAMERA_PIPEWIRE_PICTURE_RGB_H

#include <array>
#include <cstdint>
#include <vector>

#include "camera_modes.h"

namespace camera_plugin {

// One pixel from Y, U and V: BT.601 at limited range, as the previews
// convert (preview_gl.cc, shaders/camera_to_rgba.comp).
std::array<uint8_t, 3> YuvToRgb(uint8_t y, uint8_t u, uint8_t v);

// A picture as the stream keeps it (YUY2 or RGB rows without padding, NV12 as
// CopyNv12 leaves it) to RGB rows without padding: |rgb| has room for
// |width| x |height| x 3 bytes.  For takePicture where there is no GL preview
// to read back.
void PictureToRgb(CameraFormat format,
                  const uint8_t* picture,
                  int width,
                  int height,
                  uint8_t* rgb);

// |rgb|, |width| x |height| pixels without padding, turned |rotation| degrees
// counterclockwise: 0, 90, 180 or 270.  At 90 and 270 the result is |height|
// wide.
std::vector<uint8_t> TurnRgb(std::vector<uint8_t> rgb,
                             int width,
                             int height,
                             int rotation);

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_PICTURE_RGB_H
