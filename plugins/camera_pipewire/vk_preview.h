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

#ifndef PLUGINS_CAMERA_PIPEWIRE_VK_PREVIEW_H
#define PLUGINS_CAMERA_PIPEWIRE_VK_PREVIEW_H

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>

#include <flutter_texture_registrar.h>
#include <vulkan/vulkan.h>

#include "camera_modes.h"

namespace camera_plugin {

// The preview as VkImage textures on the shell's Vulkan device, for the
// Vulkan backends (kFlutterDesktopGpuSurfaceTypeVkImage), which have no GL.
// A ring of RGBA images: the stream's thread has the GPU convert each picture
// into one the engine is not holding, and the raster thread hands the engine
// the newest.  As video_player_linux's VkFrameRing, which flutter_texture_
// registrar.h's contract is for.
class VkPreview {
 public:
  // Null when the backend is not a Vulkan one, or setup fails (logged).
  static std::unique_ptr<VkPreview> Create(CameraFormat format,
                                           uint32_t width,
                                           uint32_t height);
  ~VkPreview();
  VkPreview(const VkPreview&) = delete;
  VkPreview& operator=(const VkPreview&) = delete;

  // The size of a picture Draw takes: YUY2 or RGB rows without padding, or
  // NV12 as CopyNv12 leaves it.
  [[nodiscard]] size_t PictureBytes() const;

  enum class Drawn : uint8_t {
    kYes,
    // Every other image is still the engine's: the picture is left out.
    kDropped,
    kFailed,
  };
  // The stream's thread.  Converts |picture| into a free image and waits for
  // the GPU, so the image is complete when the caller marks the frame
  // available.
  Drawn Draw(const uint8_t* picture);

  // The raster thread, from the GPU-surface callback: the newest image, or
  // null before the first.  Each non-null return is released once through
  // the descriptor's release_callback.
  const FlutterDesktopGpuSurfaceDescriptor* Acquire();

 private:
  struct Fn;
  struct Slot {
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory image_memory{VK_NULL_HANDLE};
    VkImageView view{VK_NULL_HANDLE};
    VkBuffer staging{VK_NULL_HANDLE};
    VkDeviceMemory staging_memory{VK_NULL_HANDLE};
    uint8_t* mapped{nullptr};
    VkDescriptorSet set{VK_NULL_HANDLE};
    VkCommandBuffer cmd{VK_NULL_HANDLE};
    VkFence fence{VK_NULL_HANDLE};
    FlutterDesktopVulkanImage vk_image{};
    FlutterDesktopGpuSurfaceDescriptor descriptor{};
    int engine_refs{0};  // under VkPreview::mutex_
    // A conversion whose wait timed out: the GPU may still be using the
    // image and the buffer.  Under VkPreview::mutex_.
    bool in_flight{false};
    VkPreview* preview{nullptr};
  };
  // Three: the engine keeps the current image until the next one is marked
  // and its work retires, and the contract asks for at least two.
  static constexpr size_t kSlots = 3;

  VkPreview(CameraFormat format, uint32_t width, uint32_t height);
  bool Init();
  bool InitPipeline();
  bool InitSlot(Slot& slot);
  // A slot neither the engine nor the GPU uses, or -1.
  int FreeSlot();
  bool Convert(Slot& slot);
  static void Release(void* release_context);

  const CameraFormat format_;
  const uint32_t width_;
  const uint32_t height_;
  std::unique_ptr<Fn> fn_;
  VkPhysicalDevice physical_device_{VK_NULL_HANDLE};
  VkDevice device_{VK_NULL_HANDLE};
  VkQueue queue_{VK_NULL_HANDLE};
  uint32_t queue_family_{0};
  VkCommandPool pool_{VK_NULL_HANDLE};
  VkDescriptorSetLayout set_layout_{VK_NULL_HANDLE};
  VkDescriptorPool set_pool_{VK_NULL_HANDLE};
  VkPipelineLayout pipeline_layout_{VK_NULL_HANDLE};
  VkPipeline pipeline_{VK_NULL_HANDLE};
  std::array<Slot, kSlots> slots_{};
  std::mutex mutex_;
  int current_{-1};  // under mutex_
  // Whether the engine has taken an image: an engine from before Flutter
  // 3.50 takes the texture and never asks for one.  Under mutex_.
  bool taken_{false};
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_VK_PREVIEW_H
