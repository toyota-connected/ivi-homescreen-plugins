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

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

#include <vulkan/vulkan_core.h>

#include <flutter_texture_registrar.h>

namespace video_player_linux {

// RGBA video frames as VkImage textures on the shell's Vulkan device, for the
// Vulkan backends (kFlutterDesktopGpuSurfaceTypeVkImage).  A ring of images:
// the streaming thread uploads each frame into one the engine is not holding,
// and the raster thread hands the engine the newest.  See
// flutter_texture_registrar.h for the contract this follows.
class VkFrameRing {
 public:
  // nullptr when the active backend is not Vulkan, or setup fails (logged).
  static std::shared_ptr<VkFrameRing> Create(uint32_t width, uint32_t height);

  ~VkFrameRing();
  VkFrameRing(const VkFrameRing&) = delete;
  VkFrameRing& operator=(const VkFrameRing&) = delete;

  // Streaming thread.  Copies one RGBA frame, |stride| bytes per row, into a
  // free image and waits for the upload, so the image is complete when the
  // caller marks the frame available.  False when every image is still held
  // by the engine (the frame is dropped) or the upload failed.
  bool Upload(const uint8_t* rgba, size_t stride);

  // Raster thread, from the GPU-surface callback: the newest uploaded image,
  // or nullptr before the first one.  Each non-null return is released once
  // through the descriptor's release_callback.
  const FlutterDesktopGpuSurfaceDescriptor* Acquire();

 private:
  struct Fn;
  struct Slot {
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory image_memory{VK_NULL_HANDLE};
    VkBuffer staging{VK_NULL_HANDLE};
    VkDeviceMemory staging_memory{VK_NULL_HANDLE};
    uint8_t* mapped{nullptr};
    VkCommandBuffer cmd{VK_NULL_HANDLE};
    VkFence fence{VK_NULL_HANDLE};
    FlutterDesktopVulkanImage vk_image{};
    FlutterDesktopGpuSurfaceDescriptor descriptor{};
    int engine_refs{0};  // under VkFrameRing::mutex_
    // A submit whose fence wait timed out: the GPU may still be copying into
    // the image or reading the staging buffer.  Under VkFrameRing::mutex_.
    bool in_flight{false};
    VkFrameRing* ring{nullptr};
  };

  // Three: the engine keeps the current image until the next one is marked
  // and its GPU work retires, and the contract asks for at least two.
  static constexpr size_t kSlots = 3;

  VkFrameRing(uint32_t width, uint32_t height);
  bool Init();
  bool InitSlot(Slot& slot);
  bool RecordAndSubmit(Slot& slot);
  static void Release(void* release_context);

  const uint32_t width_;
  const uint32_t height_;
  std::unique_ptr<Fn> fn_;
  VkPhysicalDevice physical_device_{VK_NULL_HANDLE};
  VkDevice device_{VK_NULL_HANDLE};
  VkQueue queue_{VK_NULL_HANDLE};
  uint32_t queue_family_{0};
  VkCommandPool pool_{VK_NULL_HANDLE};
  std::array<Slot, kSlots> slots_{};

  std::mutex mutex_;
  int current_{-1};  // newest uploaded slot, under mutex_
};

}  // namespace video_player_linux
