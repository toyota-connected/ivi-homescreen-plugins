// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#include "vulkan/dmabuf_import.h"

#include <fcntl.h>
#include <unistd.h>

#include <cstdlib>
#include <string_view>

#include <ihs/platform_view.h>

#include "logging/logging.h"

namespace plugin_common::vulkan {

int32_t FindMemoryType(const VkPhysicalDeviceMemoryProperties& props,
                       const uint32_t type_bits,
                       const VkMemoryPropertyFlags want) {
  for (uint32_t i = 0; i < props.memoryTypeCount; ++i) {
    if ((type_bits & (1u << i)) != 0 &&
        (props.memoryTypes[i].propertyFlags & want) == want) {
      return static_cast<int32_t>(i);
    }
  }
  return -1;
}

std::unique_ptr<DmaBufImport> DmaBufImport::Create(const IhsVulkanContext& ctx,
                                                   const char* off,
                                                   const char* tag) {
  const char* env = off != nullptr ? std::getenv(off) : nullptr;
  if (env != nullptr && std::string_view(env) == "0") {
    return nullptr;
  }
  const auto enabled = [&ctx](const std::string_view name) {
    for (size_t i = 0; i < ctx.device_extension_count; ++i) {
      if (name == ctx.device_extensions[i]) {
        return true;
      }
    }
    return false;
  };
  if (ctx.api_version < VK_API_VERSION_1_1 ||
      !enabled(VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME) ||
      !enabled(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) {
    return nullptr;
  }
  std::unique_ptr<DmaBufImport> self(new DmaBufImport());
  self->physical_device_ = static_cast<VkPhysicalDevice>(ctx.physical_device);
  self->device_ = static_cast<VkDevice>(ctx.device);
  self->tag_ = tag != nullptr ? tag : "";
  if (enabled(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) {
    self->foreign_family_ = VK_QUEUE_FAMILY_FOREIGN_EXT;
  }
  const auto gipa =
      reinterpret_cast<PFN_vkGetInstanceProcAddr>(ctx.get_instance_proc_addr);
  const auto instance = static_cast<VkInstance>(ctx.instance);
  if (gipa == nullptr) {
    return nullptr;
  }
  const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      gipa(instance, "vkGetDeviceProcAddr"));
  const auto properties =
      reinterpret_cast<PFN_vkGetPhysicalDeviceExternalBufferProperties>(
          gipa(instance, "vkGetPhysicalDeviceExternalBufferProperties"));
  self->GetPhysicalDeviceMemoryProperties =
      reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
          gipa(instance, "vkGetPhysicalDeviceMemoryProperties"));
  if (gdpa == nullptr || properties == nullptr ||
      self->GetPhysicalDeviceMemoryProperties == nullptr) {
    return nullptr;
  }
  bool ok = true;
  const auto device_fn = [&](const char* name) {
    auto p = gdpa(self->device_, name);
    ok = ok && p != nullptr;
    return p;
  };
#define PLUGIN_COMMON_VK_FN(name) \
  self->name = reinterpret_cast<PFN_vk##name>(device_fn("vk" #name))
  PLUGIN_COMMON_VK_FN(CreateBuffer);
  PLUGIN_COMMON_VK_FN(DestroyBuffer);
  PLUGIN_COMMON_VK_FN(GetBufferMemoryRequirements);
  PLUGIN_COMMON_VK_FN(AllocateMemory);
  PLUGIN_COMMON_VK_FN(FreeMemory);
  PLUGIN_COMMON_VK_FN(BindBufferMemory);
  PLUGIN_COMMON_VK_FN(GetMemoryFdPropertiesKHR);
#undef PLUGIN_COMMON_VK_FN
  if (!ok) {
    return nullptr;
  }
  VkPhysicalDeviceExternalBufferInfo want{};
  want.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO;
  want.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  want.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  VkExternalBufferProperties got{};
  got.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
  properties(self->physical_device_, &want, &got);
  if ((got.externalMemoryProperties.externalMemoryFeatures &
       VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) == 0) {
    return nullptr;
  }
  return self;
}

bool DmaBufImport::Import(const int fd,
                          const VkDeviceSize size,
                          const VkDeviceSize end,
                          const VkDeviceSize read_size,
                          Buffer& out) const {
  out = Buffer{};
  VkExternalMemoryBufferCreateInfo external{};
  external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
  external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  VkBufferCreateInfo buffer_info{};
  buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_info.pNext = &external;
  buffer_info.size = size;
  buffer_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  VkMemoryFdPropertiesKHR fd_props{};
  fd_props.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR;
  VkResult rc = CreateBuffer(device_, &buffer_info, nullptr, &out.buffer);
  if (rc == VK_SUCCESS) {
    rc = GetMemoryFdPropertiesKHR(
        device_, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fd_props);
  }
  if (rc != VK_SUCCESS) {
    ihs::log::warn("{} dma-buf import failed ({}); copying instead", tag_,
                   static_cast<int>(rc));
    Destroy(out);
    out = Buffer{};
    return false;
  }
  VkMemoryRequirements req{};
  GetBufferMemoryRequirements(device_, out.buffer, &req);
  // Some devices want more memory than the buffer's size (V3D 256 bytes), and
  // the dma-buf has no more.  Then only what is read.
  const VkDeviceSize needed = (end + read_size - 1) & ~(read_size - 1);
  if (req.size > size && needed < size) {
    DestroyBuffer(device_, out.buffer, nullptr);
    out.buffer = VK_NULL_HANDLE;
    buffer_info.size = needed;
    if (CreateBuffer(device_, &buffer_info, nullptr, &out.buffer) !=
        VK_SUCCESS) {
      out = Buffer{};
      return false;
    }
    GetBufferMemoryRequirements(device_, out.buffer, &req);
  }
  VkPhysicalDeviceMemoryProperties props{};
  GetPhysicalDeviceMemoryProperties(physical_device_, &props);
  const int32_t type =
      FindMemoryType(props, req.memoryTypeBits & fd_props.memoryTypeBits, 0);
  // On success the device owns the descriptor it is given.
  const int own = type < 0 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (own < 0) {
    ihs::log::warn("{} dma-buf import: no memory type; copying", tag_);
    Destroy(out);
    out = Buffer{};
    return false;
  }
  // The dedicated allocation comes first in the chain: VeriSilicon sees it
  // only there, and otherwise imports, without an error, memory that is not
  // the dma-buf's.
  VkImportMemoryFdInfoKHR import_info{};
  import_info.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR;
  import_info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  import_info.fd = own;
  VkMemoryDedicatedAllocateInfo dedicated{};
  dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
  dedicated.pNext = &import_info;
  dedicated.buffer = out.buffer;
  VkMemoryAllocateInfo alloc{};
  alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc.pNext = &dedicated;
  alloc.allocationSize = req.size;
  alloc.memoryTypeIndex = static_cast<uint32_t>(type);
  rc = AllocateMemory(device_, &alloc, nullptr, &out.memory);
  if (rc != VK_SUCCESS) {
    close(own);
    out.memory = VK_NULL_HANDLE;
  } else {
    rc = BindBufferMemory(device_, out.buffer, out.memory, 0);
  }
  if (rc != VK_SUCCESS) {
    ihs::log::warn(
        "{} dma-buf import failed ({}): {} bytes, the device wants {}; "
        "copying instead",
        tag_, static_cast<int>(rc), size, req.size);
    Destroy(out);
    out = Buffer{};
    return false;
  }
  return true;
}

void DmaBufImport::Destroy(const Buffer& buffer) const {
  if (buffer.buffer != VK_NULL_HANDLE) {
    DestroyBuffer(device_, buffer.buffer, nullptr);
  }
  if (buffer.memory != VK_NULL_HANDLE) {
    FreeMemory(device_, buffer.memory, nullptr);  // closes its descriptor
  }
}

}  // namespace plugin_common::vulkan
