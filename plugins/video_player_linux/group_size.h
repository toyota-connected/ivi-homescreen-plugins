// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>

namespace video_player_linux {

// The size of the conversion shader's workgroups, in invocations.  Each one
// converts 16x2 pixels.
struct GroupSize {
  uint32_t x{8};
  uint32_t y{8};
  const char* why{"default"};
};

// What the device allows.
struct GroupLimits {
  uint32_t invocations{128};
  uint32_t x{128};
  uint32_t y{128};
};

// "16x16" and the like: two decimal numbers from 1 to 1024 with an 'x'
// between them and nothing else.
inline std::optional<GroupSize> ParseGroupSize(const std::string_view text) {
  const auto number = [](const std::string_view digits) -> uint32_t {
    uint32_t value = 0;
    const char* const end = digits.data() + digits.size();
    const auto [stop, error] = std::from_chars(digits.data(), end, value);
    return error == std::errc() && stop == end ? value : 0;
  };
  const auto split = text.find('x');
  if (split == std::string_view::npos) {
    return std::nullopt;
  }
  const uint32_t x = number(text.substr(0, split));
  const uint32_t y = number(text.substr(split + 1));
  if (x == 0 || y == 0 || x > 1024 || y > 1024) {
    return std::nullopt;
  }
  return GroupSize{x, y, "VIDEO_PLAYER_VK_GROUP"};
}

inline bool Fits(const GroupSize& g, const GroupLimits& limits) {
  return g.x <= limits.x && g.y <= limits.y &&
         static_cast<uint64_t>(g.x) * g.y <= limits.invocations;
}

// The best size measured for a GPU, by its vendor and the start of its name:
// how well a size works depends on the GPU, its driver, and where the frames
// come from.  Measured with 1080p frames:
//   VeriSilicon (i.MX 8M Plus), 6.4.11.p4: 8x8 26 ms, 8x16 26 ms, 16x8 32 ms,
//     4x8 28 ms, 32x4 43 ms; a decoder's frames, read in place.
//   V3D 4.2 (Raspberry Pi 4), Mesa 26.2: 16x16 23 ms, 8x16 27 ms, 8x8 36 ms,
//     4x8 61 ms; a software decoder's frames, copied.
//   V3D 7.1 (Raspberry Pi 5), Mesa 26.2: 16x16 10 ms, 32x8 10 ms, 64x4 10 ms,
//     8x16 12 ms, 32x4 12 ms, 16x8 13 ms, 8x8 18 ms, 16x4 19 ms, 4x8 31 ms,
//     4x4 61 ms; copied frames, the same from a software decoder and from
//     the HEVC one.
// Unlisted GPUs get 8x8.
inline GroupSize ChooseGroupSize(const uint32_t vendor,
                                 const std::string_view device_name,
                                 const GroupLimits& limits,
                                 const char* env) {
  if (env != nullptr && *env != '\0') {
    if (const auto wanted = ParseGroupSize(env);
        wanted && Fits(*wanted, limits)) {
      return *wanted;
    }
  }
  struct Known {
    uint32_t vendor;
    std::string_view name;
    GroupSize size;
  };
  static constexpr Known kKnown[] = {
      {0x10002, "", {8, 8, "measured for VeriSilicon"}},
      {0x14e4, "V3D 4.2", {16, 16, "measured for V3D 4.2"}},
      {0x14e4, "V3D 7.1", {16, 16, "measured for V3D 7.1"}},
  };
  for (const auto& known : kKnown) {
    if (known.vendor == vendor &&
        device_name.substr(0, known.name.size()) == known.name &&
        Fits(known.size, limits)) {
      return known.size;
    }
  }
  return GroupSize{};
}

}  // namespace video_player_linux
