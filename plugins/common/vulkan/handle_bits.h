// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <type_traits>

namespace plugin_common::vulkan {

// A non-dispatchable handle as the 64-bit value FlutterDesktopVulkanImage
// carries: a pointer on 64-bit targets, already an integer on 32-bit ones.
template <typename Handle>
uint64_t HandleBits(Handle handle) {
  if constexpr (std::is_pointer_v<Handle>) {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(handle));
  } else {
    return static_cast<uint64_t>(handle);
  }
}

}  // namespace plugin_common::vulkan
