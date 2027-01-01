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

#include "nv12.h"

#include <cstring>
#include <vector>

namespace camera_plugin {

namespace {

// Whether |plane| holds |rows| rows of |row| bytes.  The last need not be
// padded.
bool Holds(const Plane& plane, const size_t row, const int rows) {
  return plane.data != nullptr && plane.stride >= 0 &&
         static_cast<size_t>(plane.stride) >= row && rows > 0 &&
         plane.size >=
             static_cast<size_t>(plane.stride) * static_cast<size_t>(rows - 1) +
                 row;
}

size_t ChromaRow(const int width) {
  return static_cast<size_t>((width + 1) / 2) * 2;
}

int ChromaRows(const int height) {
  return (height + 1) / 2;
}

}  // namespace

std::optional<Nv12Picture> FindNv12Planes(const Plane& first,
                                          const std::optional<Plane>& second,
                                          const int width,
                                          const int height) {
  if (width <= 0 || height <= 0) {
    return std::nullopt;
  }
  Nv12Picture picture;
  picture.y = first;
  if (picture.y.stride == 0) {
    picture.y.stride = width;
  }
  if (second) {
    picture.uv = *second;
    if (picture.uv.stride == 0) {
      picture.uv.stride = picture.y.stride;
    }
  } else {
    // V4L2's NV12: the UV rows follow the Y rows, as far apart.
    const size_t y_bytes =
        static_cast<size_t>(picture.y.stride) * static_cast<size_t>(height);
    if (first.data == nullptr || first.size < y_bytes) {
      return std::nullopt;
    }
    picture.uv = {first.data + y_bytes, first.size - y_bytes, picture.y.stride};
  }
  if (!Holds(picture.y, static_cast<size_t>(width), height) ||
      !Holds(picture.uv, ChromaRow(width), ChromaRows(height))) {
    return std::nullopt;
  }
  return picture;
}

size_t Nv12Bytes(const int width, const int height) {
  return static_cast<size_t>(width) * static_cast<size_t>(height) +
         ChromaRow(width) * static_cast<size_t>(ChromaRows(height));
}

void CopyNv12(const Nv12Picture& picture,
              const int width,
              const int height,
              uint8_t* out) {
  const auto copy = [&out](const Plane& plane, const size_t row,
                           const int rows) {
    for (int r = 0; r < rows; ++r) {
      std::memcpy(out,
                  plane.data + static_cast<size_t>(plane.stride) *
                                   static_cast<size_t>(r),
                  row);
      out += row;
    }
  };
  copy(picture.y, static_cast<size_t>(width), height);
  copy(picture.uv, ChromaRow(width), ChromaRows(height));
}

void Nv12ToI420(const Nv12Picture& picture,
                const int width,
                const int height,
                uint8_t* dst_y,
                const int y_stride,
                uint8_t* dst_u,
                const int u_stride,
                uint8_t* dst_v,
                const int v_stride) {
  for (int r = 0; r < height; ++r) {
    std::memcpy(dst_y + static_cast<ptrdiff_t>(y_stride) * r,
                picture.y.data + static_cast<ptrdiff_t>(picture.y.stride) * r,
                static_cast<size_t>(width));
  }
  const int pairs = (width + 1) / 2;
  // Each row is copied before it is taken apart: a camera's buffer may be
  // memory that is not cached, where reading single bytes is slow.
  std::vector<uint8_t> row(static_cast<size_t>(pairs) * 2);
  const uint8_t* uv = row.data();
  for (int r = 0; r < ChromaRows(height); ++r) {
    std::memcpy(row.data(),
                picture.uv.data + static_cast<ptrdiff_t>(picture.uv.stride) * r,
                row.size());
    uint8_t* u = dst_u + static_cast<ptrdiff_t>(u_stride) * r;
    uint8_t* v = dst_v + static_cast<ptrdiff_t>(v_stride) * r;
    for (int i = 0; i < pairs; ++i) {
      u[i] = uv[i * 2];
      v[i] = uv[i * 2 + 1];
    }
  }
}

}  // namespace camera_plugin
