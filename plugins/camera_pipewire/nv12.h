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

#ifndef PLUGINS_CAMERA_PIPEWIRE_NV12_H
#define PLUGINS_CAMERA_PIPEWIRE_NV12_H

#include <cstddef>
#include <cstdint>
#include <optional>

namespace camera_plugin {

// One plane of a picture as PipeWire gives it: |size| bytes, rows |stride|
// bytes apart.
struct Plane {
  const uint8_t* data{};
  size_t size{};
  int stride{};
};

// An NV12 picture: a Y plane of |height| rows of |width| bytes, then a plane of
// (|height| + 1) / 2 rows of interleaved U and V, a pair for each two pixels.
struct Nv12Picture {
  Plane y;
  Plane uv;
};

// The planes of a |width| by |height| NV12 picture: in |second| where PipeWire
// gives two, or else after the Y plane in |first|, rows as far apart.  A
// stride of 0 is |width|.  Empty if either is too small for the picture.
std::optional<Nv12Picture> FindNv12Planes(const Plane& first,
                                          const std::optional<Plane>& second,
                                          int width,
                                          int height);

// The bytes CopyNv12 writes: the planes with no padding.
size_t Nv12Bytes(int width, int height);

// Copies |picture|'s rows to |out| with no padding: the Y plane, then the UV
// plane in rows of (|width| + 1) / 2 pairs.
void CopyNv12(const Nv12Picture& picture, int width, int height, uint8_t* out);

// Converts |picture| to I420: the same Y, and U and V each in a plane of its
// own.
void Nv12ToI420(const Nv12Picture& picture,
                int width,
                int height,
                uint8_t* dst_y,
                int y_stride,
                uint8_t* dst_u,
                int u_stride,
                uint8_t* dst_v,
                int v_stride);

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_NV12_H
