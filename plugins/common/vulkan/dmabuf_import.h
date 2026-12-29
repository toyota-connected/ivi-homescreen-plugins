// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <cstdint>
#include <memory>

#include <vulkan/vulkan.h>

struct IhsVulkanContext;

namespace plugin_common::vulkan {

// Imports dma-bufs as storage buffers on the shell's Vulkan device, for a
// compute shader to read in place.  Its entry points come through the shell's
// vkGetInstanceProcAddr, not libvulkan.
class DmaBufImport {
 public:
  // Null when the device cannot import dma-bufs as storage buffers, or when
  // the environment variable |off| is "0".  |tag| starts its log lines, such
  // as "[VkPreview]".
  static std::unique_ptr<DmaBufImport> Create(const IhsVulkanContext& ctx,
                                              const char* off,
                                              const char* tag);

  // The queue family the buffers are with when Vulkan is not using them:
  // VK_QUEUE_FAMILY_FOREIGN_EXT where the device has it.
  uint32_t foreign_family() const { return foreign_family_; }

  struct Buffer {
    VkBuffer buffer{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
  };

  // |fd|'s first |size| bytes as a buffer, of which the shader reads to |end|,
  // in reads of |read_size| bytes, a power of two.  The device owns a
  // duplicate of |fd|; the caller keeps |fd|.  False, with nothing left to
  // free, when the device refuses it.
  bool Import(int fd,
              VkDeviceSize size,
              VkDeviceSize end,
              VkDeviceSize read_size,
              Buffer& out) const;
  void Destroy(const Buffer& buffer) const;

 private:
  DmaBufImport() = default;

  VkPhysicalDevice physical_device_{VK_NULL_HANDLE};
  VkDevice device_{VK_NULL_HANDLE};
  uint32_t foreign_family_{VK_QUEUE_FAMILY_EXTERNAL};
  const char* tag_{""};
  PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties{};
  PFN_vkCreateBuffer CreateBuffer{};
  PFN_vkDestroyBuffer DestroyBuffer{};
  PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements{};
  PFN_vkAllocateMemory AllocateMemory{};
  PFN_vkFreeMemory FreeMemory{};
  PFN_vkBindBufferMemory BindBufferMemory{};
  PFN_vkGetMemoryFdPropertiesKHR GetMemoryFdPropertiesKHR{};
};

// The first memory type in |type_bits| with all of |want|, or -1.
int32_t FindMemoryType(const VkPhysicalDeviceMemoryProperties& props,
                       uint32_t type_bits,
                       VkMemoryPropertyFlags want);

}  // namespace plugin_common::vulkan
