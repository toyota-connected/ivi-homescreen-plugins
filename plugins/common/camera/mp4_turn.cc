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

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ios>
#include <map>
#include <string_view>
#include <system_error>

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

// Reads a big-endian number of |bytes| bytes.  0 past the end of the file.
uint64_t Read(std::fstream& file, const std::streamoff at, const int bytes) {
  std::array<uint8_t, 8> raw{};
  file.seekg(at);
  if (!file.read(reinterpret_cast<char*>(raw.data()), bytes)) {
    file.clear();
    return 0;
  }
  uint64_t value = 0;
  for (int i = 0; i < bytes; ++i) {
    value = value << 8 | raw.at(static_cast<size_t>(i));
  }
  return value;
}

// In the headers of a movie, a track and its media, what follows the two times:
// the units in a second, or the track's number.
uint32_t AfterTimes(std::fstream& file, const std::streamoff header) {
  const bool long_times = Read(file, header, 1) == 1;
  return static_cast<uint32_t>(Read(file, header + (long_times ? 20 : 12), 4));
}

// The units in a second of each track, by its number.
std::map<uint32_t, uint32_t> TrackScales(std::fstream& file,
                                         const std::streamoff end) {
  std::map<uint32_t, uint32_t> scales;
  FindBox(file, 0, end, "moov", [&](const auto from, const auto to) {
    FindBox(file, from, to, "trak", [&](const auto in, const auto out) {
      uint32_t track = 0;
      FindBox(file, in, out, "tkhd", [&](const auto header, const auto) {
        track = AfterTimes(file, header);
        return true;
      });
      FindBox(file, in, out, "mdia", [&](const auto media, const auto last) {
        return FindBox(file, media, last, "mdhd",
                       [&](const auto header, const auto) {
                         scales[track] = AfterTimes(file, header);
                         return true;
                       });
      });
      return false;
    });
    return true;
  });
  return scales;
}

// When the part of a piece that is one track's, a traf, ends, in seconds.
double PieceEnd(std::fstream& file,
                const std::streamoff from,
                const std::streamoff to,
                const std::map<uint32_t, uint32_t>& scales) {
  uint32_t track = 0;
  uint64_t time = 0;
  FindBox(file, from, to, "tfhd", [&](const auto header, const auto) {
    track = static_cast<uint32_t>(Read(file, header + 4, 4));
    return true;
  });
  FindBox(file, from, to, "tfdt", [&](const auto header, const auto) {
    time = Read(file, header + 4, Read(file, header, 1) == 1 ? 8 : 4);
    return true;
  });
  FindBox(file, from, to, "trun", [&](const auto header, const auto last) {
    // What there is of each sample, and before the first.
    const uint64_t flags = Read(file, header + 1, 3);
    if ((flags & 0x100) == 0) {
      return false;  // no durations
    }
    std::streamoff step = 0;
    for (const uint64_t flag : {0x100, 0x200, 0x400, 0x800}) {
      step += (flags & flag) != 0 ? 4 : 0;
    }
    std::streamoff at = header + 8;
    at += (flags & 0x1) != 0 ? 4 : 0;
    at += (flags & 0x4) != 0 ? 4 : 0;
    for (uint64_t n = Read(file, header + 4, 4); n > 0 && at + step <= last;
         --n, at += step) {
      time += Read(file, at, 4);
    }
    return false;
  });
  const auto scale = scales.find(track);
  return scale == scales.end() || scale->second == 0
             ? 0
             : static_cast<double>(time) / scale->second;
}

// Writes the length of a movie in pieces into its header.
void WriteLength(std::fstream& file,
                 const std::streamoff end,
                 const double seconds) {
  FindBox(file, 0, end, "moov", [&](const auto from, const auto to) {
    uint32_t scale = 0;
    FindBox(file, from, to, "mvhd", [&](const auto header, const auto) {
      scale = AfterTimes(file, header);
      return true;
    });
    return FindBox(file, from, to, "mvex", [&](const auto in, const auto out) {
      return FindBox(file, in, out, "mehd", [&](const auto header, const auto) {
        const auto length =
            static_cast<uint64_t>(std::llround(seconds * scale));
        const bool is_long = Read(file, header, 1) == 1;
        std::array<uint8_t, 8> bytes{};
        Put32(bytes.data(), static_cast<uint32_t>(length >> 32));
        Put32(&bytes[4], static_cast<uint32_t>(length));
        file.seekp(header + 4);
        file.write(reinterpret_cast<const char*>(&bytes[is_long ? 0 : 4]),
                   is_long ? 8 : 4);
        file.flush();
        return true;
      });
    });
  });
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

bool TrimMp4(const std::string& path) {
  std::streamoff whole = 0;
  {
    std::fstream file(path, std::ios::in | std::ios::out | std::ios::binary);
    file.seekg(0, std::ios::end);
    const std::streamoff end = file.tellg();
    if (!file) {
      return false;
    }
    const std::map<uint32_t, uint32_t> scales = TrackScales(file, end);
    double seconds = 0;
    // Each piece is its index, a moof, and then its data, an mdat.  A box that
    // is cut short ends the search.
    FindBox(file, 0, end, "moof", [&](const auto from, const auto to) {
      const bool has_data =
          FindBox(file, to, end, "mdat", [&](const auto, const auto data_end) {
            whole = data_end;
            return true;
          });
      if (has_data) {
        FindBox(file, from, to, "traf", [&](const auto in, const auto out) {
          seconds = std::max(seconds, PieceEnd(file, in, out, scales));
          return false;
        });
      }
      return !has_data;
    });
    if (whole == 0) {
      return false;
    }
    WriteLength(file, end, seconds);
  }
  std::error_code error;
  std::filesystem::resize_file(path, static_cast<uintmax_t>(whole), error);
  return !error;
}

}  // namespace camera_plugin
