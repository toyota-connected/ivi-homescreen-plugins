// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

namespace plugin_common::vulkan {

// The size of a compute shader's workgroups, in invocations.  Which size works
// best depends on the GPU, its driver and the shader, so each plugin keeps a
// table of its own.
struct GroupSize {
  uint32_t x{8};
  uint32_t y{8};
  const char* why{"default"};
};

// What the device allows (VkPhysicalDeviceLimits).
struct GroupLimits {
  uint32_t invocations{128};
  uint32_t x{128};
  uint32_t y{128};
};

// "16x16" and the like: two decimal numbers from 1 to 1024 with an 'x'
// between them and nothing else.  |why| says where it came from.
inline std::optional<GroupSize> ParseGroupSize(const std::string_view text,
                                               const char* why) {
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
  return GroupSize{x, y, why};
}

inline bool Fits(const GroupSize& g, const GroupLimits& limits) {
  return g.x <= limits.x && g.y <= limits.y &&
         static_cast<uint64_t>(g.x) * g.y <= limits.invocations;
}

}  // namespace plugin_common::vulkan
