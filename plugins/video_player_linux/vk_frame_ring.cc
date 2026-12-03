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

#include "vk_frame_ring.h"

#include <cstring>
#include <type_traits>

#include <ihs/platform_view.h>

#include "plugins/common/common.h"

namespace video_player_linux {

namespace {

// How long an upload may take before the frame is given up on.  An upload
// is one buffer-to-image copy; this only bounds a wedged queue.  It runs
// inside TextureBeginWork/EndWork, and shutdown waits at most 500 ms for open
// work, so stay well below that.
constexpr uint64_t kUploadTimeoutNs = 200'000'000;
// How long teardown waits for an upload that timed out.
constexpr uint64_t kTeardownWaitNs = 1'000'000'000;

}  // namespace

// Entry points, loaded through the shell's (interposed) vkGetInstanceProcAddr
// rather than vulkan.hpp's shared dispatcher: that dispatcher's storage is
// defined by whichever Vulkan backend is built, and a plugin defining it too
// would collide in builds without one.
struct VkFrameRing::Fn {
  PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
  PFN_vkCreateImage CreateImage;
  PFN_vkDestroyImage DestroyImage;
  PFN_vkGetImageMemoryRequirements GetImageMemoryRequirements;
  PFN_vkBindImageMemory BindImageMemory;
  PFN_vkCreateBuffer CreateBuffer;
  PFN_vkDestroyBuffer DestroyBuffer;
  PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
  PFN_vkBindBufferMemory BindBufferMemory;
  PFN_vkAllocateMemory AllocateMemory;
  PFN_vkFreeMemory FreeMemory;
  PFN_vkMapMemory MapMemory;
  PFN_vkCreateCommandPool CreateCommandPool;
  PFN_vkDestroyCommandPool DestroyCommandPool;
  PFN_vkAllocateCommandBuffers AllocateCommandBuffers;
  PFN_vkResetCommandBuffer ResetCommandBuffer;
  PFN_vkBeginCommandBuffer BeginCommandBuffer;
  PFN_vkEndCommandBuffer EndCommandBuffer;
  PFN_vkCmdPipelineBarrier CmdPipelineBarrier;
  PFN_vkCmdCopyBufferToImage CmdCopyBufferToImage;
  PFN_vkCreateFence CreateFence;
  PFN_vkDestroyFence DestroyFence;
  PFN_vkResetFences ResetFences;
  PFN_vkWaitForFences WaitForFences;
  PFN_vkGetFenceStatus GetFenceStatus;
  PFN_vkQueueSubmit QueueSubmit;
};

std::shared_ptr<VkFrameRing> VkFrameRing::Create(const uint32_t width,
                                                 const uint32_t height) {
  if (width == 0 || height == 0) {
    return nullptr;
  }
  std::shared_ptr<VkFrameRing> ring(new VkFrameRing(width, height));
  if (!ring->Init()) {
    return nullptr;
  }
  return ring;
}

VkFrameRing::VkFrameRing(const uint32_t width, const uint32_t height)
    : width_(width), height_(height), fn_(std::make_unique<Fn>()) {}

bool VkFrameRing::Init() {
  IhsVulkanContext ctx{};
  ctx.struct_size = sizeof(ctx);
  if (ihs_pv_vulkan_context(&ctx) != IHS_PV_OK || ctx.device == nullptr ||
      ctx.get_instance_proc_addr == nullptr) {
    return false;  // not a Vulkan backend: the GL path applies
  }
  physical_device_ = static_cast<VkPhysicalDevice>(ctx.physical_device);
  device_ = static_cast<VkDevice>(ctx.device);
  queue_ = static_cast<VkQueue>(ctx.queue);
  queue_family_ = ctx.queue_family_index;

  const auto gipa =
      reinterpret_cast<PFN_vkGetInstanceProcAddr>(ctx.get_instance_proc_addr);
  const auto instance = static_cast<VkInstance>(ctx.instance);
  const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      gipa(instance, "vkGetDeviceProcAddr"));
  if (gdpa == nullptr) {
    ihs::log::error("[VideoPlayer] vkGetDeviceProcAddr unavailable");
    return false;
  }
  bool ok = true;
  const auto instance_fn = [&](const char* name) {
    auto p = gipa(instance, name);
    ok = ok && p != nullptr;
    return p;
  };
  const auto device_fn = [&](const char* name) {
    auto p = gdpa(device_, name);
    ok = ok && p != nullptr;
    return p;
  };
  auto& f = *fn_;
  f.GetPhysicalDeviceMemoryProperties =
      reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
          instance_fn("vkGetPhysicalDeviceMemoryProperties"));
#define IHS_VP_DEVICE_FN(name) \
  f.name = reinterpret_cast<PFN_vk##name>(device_fn("vk" #name))
  IHS_VP_DEVICE_FN(CreateImage);
  IHS_VP_DEVICE_FN(DestroyImage);
  IHS_VP_DEVICE_FN(GetImageMemoryRequirements);
  IHS_VP_DEVICE_FN(BindImageMemory);
  IHS_VP_DEVICE_FN(CreateBuffer);
  IHS_VP_DEVICE_FN(DestroyBuffer);
  IHS_VP_DEVICE_FN(GetBufferMemoryRequirements);
  IHS_VP_DEVICE_FN(BindBufferMemory);
  IHS_VP_DEVICE_FN(AllocateMemory);
  IHS_VP_DEVICE_FN(FreeMemory);
  IHS_VP_DEVICE_FN(MapMemory);
  IHS_VP_DEVICE_FN(CreateCommandPool);
  IHS_VP_DEVICE_FN(DestroyCommandPool);
  IHS_VP_DEVICE_FN(AllocateCommandBuffers);
  IHS_VP_DEVICE_FN(ResetCommandBuffer);
  IHS_VP_DEVICE_FN(BeginCommandBuffer);
  IHS_VP_DEVICE_FN(EndCommandBuffer);
  IHS_VP_DEVICE_FN(CmdPipelineBarrier);
  IHS_VP_DEVICE_FN(CmdCopyBufferToImage);
  IHS_VP_DEVICE_FN(CreateFence);
  IHS_VP_DEVICE_FN(DestroyFence);
  IHS_VP_DEVICE_FN(ResetFences);
  IHS_VP_DEVICE_FN(WaitForFences);
  IHS_VP_DEVICE_FN(GetFenceStatus);
  IHS_VP_DEVICE_FN(QueueSubmit);
#undef IHS_VP_DEVICE_FN
  if (!ok) {
    ihs::log::error("[VideoPlayer] a Vulkan entry point is missing");
    return false;
  }

  VkCommandPoolCreateInfo pool_info{};
  pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pool_info.queueFamilyIndex = queue_family_;
  if (f.CreateCommandPool(device_, &pool_info, nullptr, &pool_) != VK_SUCCESS) {
    ihs::log::error("[VideoPlayer] vkCreateCommandPool failed");
    return false;
  }
  for (auto& slot : slots_) {
    if (!InitSlot(slot)) {
      return false;  // the destructor frees what was made
    }
  }
  ihs::log::info("[VideoPlayer] Vulkan textures: {}x{} RGBA, {} images", width_,
                 height_, kSlots);
  return true;
}

namespace {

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

}  // namespace

bool VkFrameRing::InitSlot(Slot& slot) {
  auto& f = *fn_;
  slot.ring = this;
  VkPhysicalDeviceMemoryProperties props{};
  f.GetPhysicalDeviceMemoryProperties(physical_device_, &props);

  VkImageCreateInfo image_info{};
  image_info.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
  image_info.imageType = VK_IMAGE_TYPE_2D;
  image_info.format = VK_FORMAT_R8G8B8A8_UNORM;
  image_info.extent = {width_, height_, 1};
  image_info.mipLevels = 1;
  image_info.arrayLayers = 1;
  image_info.samples = VK_SAMPLE_COUNT_1_BIT;
  image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
  image_info.usage =
      VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
  image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  if (f.CreateImage(device_, &image_info, nullptr, &slot.image) != VK_SUCCESS) {
    ihs::log::error("[VideoPlayer] vkCreateImage failed");
    return false;
  }
  VkMemoryRequirements image_req{};
  f.GetImageMemoryRequirements(device_, slot.image, &image_req);
  const int32_t image_type = FindMemoryType(
      props, image_req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  if (image_type < 0) {
    ihs::log::error("[VideoPlayer] no device-local memory for the texture");
    return false;
  }
  VkMemoryAllocateInfo image_alloc{};
  image_alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  image_alloc.allocationSize = image_req.size;
  image_alloc.memoryTypeIndex = static_cast<uint32_t>(image_type);
  if (f.AllocateMemory(device_, &image_alloc, nullptr, &slot.image_memory) !=
          VK_SUCCESS ||
      f.BindImageMemory(device_, slot.image, slot.image_memory, 0) !=
          VK_SUCCESS) {
    ihs::log::error("[VideoPlayer] texture memory allocation failed");
    return false;
  }

  VkBufferCreateInfo buffer_info{};
  buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_info.size = VkDeviceSize{width_} * height_ * 4;
  buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
  buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (f.CreateBuffer(device_, &buffer_info, nullptr, &slot.staging) !=
      VK_SUCCESS) {
    ihs::log::error("[VideoPlayer] vkCreateBuffer failed");
    return false;
  }
  VkMemoryRequirements buffer_req{};
  f.GetBufferMemoryRequirements(device_, slot.staging, &buffer_req);
  const int32_t buffer_type =
      FindMemoryType(props, buffer_req.memoryTypeBits,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  if (buffer_type < 0) {
    ihs::log::error("[VideoPlayer] no host-visible memory for uploads");
    return false;
  }
  VkMemoryAllocateInfo buffer_alloc{};
  buffer_alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  buffer_alloc.allocationSize = buffer_req.size;
  buffer_alloc.memoryTypeIndex = static_cast<uint32_t>(buffer_type);
  void* mapped = nullptr;
  if (f.AllocateMemory(device_, &buffer_alloc, nullptr, &slot.staging_memory) !=
          VK_SUCCESS ||
      f.BindBufferMemory(device_, slot.staging, slot.staging_memory, 0) !=
          VK_SUCCESS ||
      f.MapMemory(device_, slot.staging_memory, 0, VK_WHOLE_SIZE, 0, &mapped) !=
          VK_SUCCESS) {
    ihs::log::error("[VideoPlayer] upload buffer allocation failed");
    return false;
  }
  slot.mapped = static_cast<uint8_t*>(mapped);

  VkCommandBufferAllocateInfo cmd_info{};
  cmd_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cmd_info.commandPool = pool_;
  cmd_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cmd_info.commandBufferCount = 1;
  VkFenceCreateInfo fence_info{};
  fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  if (f.AllocateCommandBuffers(device_, &cmd_info, &slot.cmd) != VK_SUCCESS ||
      f.CreateFence(device_, &fence_info, nullptr, &slot.fence) != VK_SUCCESS) {
    ihs::log::error("[VideoPlayer] command buffer or fence creation failed");
    return false;
  }

  slot.vk_image.struct_size = sizeof(FlutterDesktopVulkanImage);
  slot.vk_image.image = HandleBits(slot.image);
  slot.vk_image.format = VK_FORMAT_R8G8B8A8_UNORM;
  slot.descriptor.struct_size = sizeof(FlutterDesktopGpuSurfaceDescriptor);
  slot.descriptor.handle = &slot.vk_image;
  slot.descriptor.width = width_;
  slot.descriptor.height = height_;
  slot.descriptor.visible_width = width_;
  slot.descriptor.visible_height = height_;
  slot.descriptor.format = kFlutterDesktopPixelFormatRGBA8888;
  slot.descriptor.release_callback = &VkFrameRing::Release;
  slot.descriptor.release_context = &slot;
  return true;
}

VkFrameRing::~VkFrameRing() {
  auto& f = *fn_;
  if (device_ == VK_NULL_HANDLE) {
    return;
  }
  // The engine released every frame before the texture's unregistration
  // completed, which is what destroys this ring.  An upload whose wait timed
  // out may still be running: give it a bounded wait, and if it has not
  // finished, leave its objects (and the pool its command buffer came from)
  // allocated rather than free memory the GPU may still write.
  bool leaked = false;
  for (auto& slot : slots_) {
    if (slot.in_flight && f.WaitForFences(device_, 1, &slot.fence, VK_TRUE,
                                          kTeardownWaitNs) != VK_SUCCESS) {
      leaked = true;
      continue;
    }
    if (slot.fence != VK_NULL_HANDLE) {
      f.DestroyFence(device_, slot.fence, nullptr);
    }
    if (slot.staging != VK_NULL_HANDLE) {
      f.DestroyBuffer(device_, slot.staging, nullptr);
    }
    if (slot.staging_memory != VK_NULL_HANDLE) {
      f.FreeMemory(device_, slot.staging_memory, nullptr);  // unmaps too
    }
    if (slot.image != VK_NULL_HANDLE) {
      f.DestroyImage(device_, slot.image, nullptr);
    }
    if (slot.image_memory != VK_NULL_HANDLE) {
      f.FreeMemory(device_, slot.image_memory, nullptr);
    }
  }
  if (leaked) {
    ihs::log::error(
        "[VideoPlayer] Vulkan upload still running at teardown; its buffers "
        "are left allocated");
    return;
  }
  if (pool_ != VK_NULL_HANDLE) {
    f.DestroyCommandPool(device_, pool_, nullptr);  // frees the buffers
  }
}

bool VkFrameRing::Upload(const uint8_t* rgba, const size_t stride) {
  const size_t row_bytes = size_t{width_} * 4;
  if (rgba == nullptr || stride < row_bytes) {
    return false;
  }
  int index = -1;
  {
    std::scoped_lock lock(mutex_);
    for (int i = 0; i < static_cast<int>(kSlots); ++i) {
      Slot& candidate = slots_[static_cast<size_t>(i)];
      if (i == current_ || candidate.engine_refs != 0) {
        continue;
      }
      // An upload that timed out is reusable once its fence has signaled;
      // until then its staging buffer and command buffer are the GPU's.
      if (candidate.in_flight) {
        if (fn_->GetFenceStatus(device_, candidate.fence) != VK_SUCCESS) {
          continue;
        }
        candidate.in_flight = false;
      }
      index = i;
      break;
    }
    if (index < 0) {
      return false;  // every other image is held or still uploading: drop it
    }
  }
  Slot& slot = slots_[static_cast<size_t>(index)];

  if (stride == row_bytes) {
    std::memcpy(slot.mapped, rgba, row_bytes * height_);
  } else {
    for (uint32_t y = 0; y < height_; ++y) {
      std::memcpy(slot.mapped + y * row_bytes, rgba + y * stride, row_bytes);
    }
  }
  const bool ok = RecordAndSubmit(slot);

  if (ok) {
    std::scoped_lock lock(mutex_);
    current_ = index;
  }
  return ok;
}

bool VkFrameRing::RecordAndSubmit(Slot& slot) {
  auto& f = *fn_;
  if (f.ResetFences(device_, 1, &slot.fence) != VK_SUCCESS ||
      f.ResetCommandBuffer(slot.cmd, 0) != VK_SUCCESS) {
    return false;
  }
  VkCommandBufferBeginInfo begin{};
  begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  if (f.BeginCommandBuffer(slot.cmd, &begin) != VK_SUCCESS) {
    return false;
  }

  VkImageMemoryBarrier to_dst{};
  to_dst.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  // The whole image is overwritten, so its old contents can be discarded.
  // The engine has released it and its sampling work has retired.
  to_dst.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  to_dst.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  to_dst.srcAccessMask = 0;
  to_dst.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  to_dst.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_dst.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_dst.image = slot.image;
  to_dst.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  f.CmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &to_dst);

  VkBufferImageCopy region{};
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.imageExtent = {width_, height_, 1};
  f.CmdCopyBufferToImage(slot.cmd, slot.staging, slot.image,
                         VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

  VkImageMemoryBarrier to_read = to_dst;
  to_read.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
  to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  to_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
  to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  f.CmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr, 0,
                       nullptr, 1, &to_read);
  if (f.EndCommandBuffer(slot.cmd) != VK_SUCCESS) {
    return false;
  }

  VkSubmitInfo submit{};
  submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &slot.cmd;
  // The queue is shared with the engine and the backend; the shell's
  // interposed loader serializes each submit (see ihs_pv_vulkan_context).
  if (f.QueueSubmit(queue_, 1, &submit, slot.fence) != VK_SUCCESS) {
    ihs::log::error("[VideoPlayer] vkQueueSubmit failed");
    return false;
  }
  {
    std::scoped_lock lock(mutex_);
    slot.in_flight = true;
  }
  // The engine samples with no further synchronization, so the copy must be
  // complete before the frame is marked available.
  if (f.WaitForFences(device_, 1, &slot.fence, VK_TRUE, kUploadTimeoutNs) !=
      VK_SUCCESS) {
    // Left in flight: Upload will not reuse this slot until its fence
    // signals, and teardown waits for it.
    ihs::log::error("[VideoPlayer] Vulkan upload did not complete");
    return false;
  }
  std::scoped_lock lock(mutex_);
  slot.in_flight = false;
  return true;
}

const FlutterDesktopGpuSurfaceDescriptor* VkFrameRing::Acquire() {
  std::scoped_lock lock(mutex_);
  if (current_ < 0) {
    return nullptr;
  }
  Slot& slot = slots_[static_cast<size_t>(current_)];
  ++slot.engine_refs;
  return &slot.descriptor;
}

void VkFrameRing::Release(void* release_context) {
  auto* slot = static_cast<Slot*>(release_context);
  std::scoped_lock lock(slot->ring->mutex_);
  if (slot->engine_refs > 0) {
    --slot->engine_refs;
  }
}

}  // namespace video_player_linux
