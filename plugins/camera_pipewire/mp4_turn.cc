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

#include "mp4_turn.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <ios>
#include <string_view>

namespace camera_plugin {

namespace {

// In a track's header, from its version on.  The times are longer in version 1.
constexpr std::streamoff kMatrix = 40;
constexpr std::streamoff kMatrixLong = 52;
constexpr size_t kMatrixBytes = 36;

uint32_t Get32(const uint8_t* from) {
  return static_cast<uint32_t>(from[0]) << 24 |
         static_cast<uint32_t>(from[1]) << 16 |
         static_cast<uint32_t>(from[2]) << 8 | static_cast<uint32_t>(from[3]);
}

void Put32(uint8_t* to, const uint32_t value) {
  to[0] = static_cast<uint8_t>(value >> 24);
  to[1] = static_cast<uint8_t>(value >> 16);
  to[2] = static_cast<uint8_t>(value >> 8);
  to[3] = static_cast<uint8_t>(value);
}

// Calls |on_box| with where the content of each |type| box from |from| to |to|
// begins and ends, until it gives true.
bool FindBox(
    std::fstream& file,
    std::streamoff from,
    const std::streamoff to,
    const std::string_view type,
    const std::function<bool(std::streamoff, std::streamoff)>& on_box) {
  while (to - from >= 8) {
    std::array<uint8_t, 16> head{};
    file.seekg(from);
    if (!file.read(reinterpret_cast<char*>(head.data()), 8)) {
      return false;
    }
    std::streamoff size = Get32(head.data());
    std::streamoff content = from + 8;
    if (size == 1) {
      if (!file.read(reinterpret_cast<char*>(&head[8]), 8)) {
        return false;
      }
      size = static_cast<std::streamoff>(
          static_cast<uint64_t>(Get32(&head[8])) << 32 | Get32(&head[12]));
      content += 8;
    } else if (size == 0) {
      size = to - from;  // up to the end
    }
    if (size < content - from || size > to - from) {
      return false;
    }
    if (std::string_view(reinterpret_cast<const char*>(&head[4]), 4) == type &&
        on_box(content, from + size)) {
      return true;
    }
    from += size;
  }
  return false;
}

// The track header's matrix, which takes a point of the picture to where it is
// shown: |clockwise|, and moved back to begin at 0, 0.  |width| and |height|
// are 16.16 numbers, as in the header.
std::array<uint8_t, kMatrixBytes> Matrix(const int clockwise,
                                         const uint32_t width,
                                         const uint32_t height) {
  constexpr uint32_t kOne = 0x00010000;
  constexpr uint32_t kMinusOne = 0xffff0000;
  // a b u, c d v, x y w
  std::array<uint32_t, 9> m = {kOne, 0, 0, 0, kOne, 0, 0, 0, 0x40000000};
  if (clockwise == 90) {
    m = {0, kOne, 0, kMinusOne, 0, 0, height, 0, m[8]};
  } else if (clockwise == 180) {
    m = {kMinusOne, 0, 0, 0, kMinusOne, 0, width, height, m[8]};
  } else if (clockwise == 270) {
    m = {0, kMinusOne, 0, kOne, 0, 0, 0, width, m[8]};
  }
  std::array<uint8_t, kMatrixBytes> bytes{};
  for (size_t i = 0; i < m.size(); ++i) {
    Put32(&bytes[i * 4], m[i]);
  }
  return bytes;
}

}  // namespace

bool TurnMp4(const std::string& path, const int clockwise) {
  std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
  file.seekg(0, std::ios::end);
  const std::streamoff end = file.tellg();
  if (!file) {
    return false;
  }
  const auto turn = [&](const std::streamoff from, const std::streamoff to) {
    uint8_t version = 0;
    std::array<uint8_t, 8> size{};
    file.seekg(from);
    file.read(reinterpret_cast<char*>(&version), 1);
    const std::streamoff matrix = from + (version == 1 ? kMatrixLong : kMatrix);
    if (to - matrix < static_cast<std::streamoff>(kMatrixBytes) +
                          static_cast<std::streamoff>(size.size())) {
      return false;
    }
    file.seekg(matrix + static_cast<std::streamoff>(kMatrixBytes));
    if (!file.read(reinterpret_cast<char*>(size.data()), size.size())) {
      return false;
    }
    const uint32_t width = Get32(size.data());
    const uint32_t height = Get32(&size[4]);
    if (width == 0 || height == 0) {
      return false;  // sound
    }
    const auto bytes = Matrix(clockwise, width, height);
    file.seekp(matrix);
    file.write(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    file.flush();
    return file.good();
  };
  return FindBox(file, 0, end, "moov", [&](const auto from, const auto to) {
    return FindBox(file, from, to, "trak", [&](const auto in, const auto out) {
      return FindBox(file, in, out, "tkhd", turn);
    });
  });
}

}  // namespace camera_plugin
