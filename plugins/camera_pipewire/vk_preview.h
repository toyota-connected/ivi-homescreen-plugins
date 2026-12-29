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
#include <vector>

#include <flutter_texture_registrar.h>
#include <vulkan/vulkan.h>

#include "camera_modes.h"

struct IhsVulkanContext;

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
    // DrawDmaBuf: the dma-buf could not be imported.  Copy the picture to
    // Draw instead.
    kNotImported,
  };
  // The stream's thread.  Converts |picture| into a free image and waits for
  // the GPU, so the image is complete when the caller marks the frame
  // available.
  Drawn Draw(const uint8_t* picture);

  // A picture in the camera's dma-buf, as PipeWire gives it: where it starts
  // in |fd| and how far apart its rows are.  For NV12 also its UV plane's,
  // which may be in a dma-buf of its own.
  struct DmaPicture {
    int fd{-1};
    uint32_t offset{0};
    uint32_t stride{0};
    int chroma_fd{-1};
    uint32_t chroma_offset{0};
    uint32_t chroma_stride{0};
  };
  // Whether the device can read the camera's dma-bufs, and CAMERA_DMABUF is
  // not 0.  Then DrawDmaBuf may be used.
  [[nodiscard]] bool CanImport() const { return can_import_; }
  // As Draw, from the camera's dma-buf with no copy: the shader reads it.
  // YUY2 and NV12 only.  The buffer must not be given back to the camera
  // before this returns.
  Drawn DrawDmaBuf(const DmaPicture& picture);
  // Lets go of the camera's dma-bufs, which the stream gives back when it
  // stops.  On the stream's thread, or with it stopped.
  void ForgetImports();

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
  // A dma-buf of the camera's as a buffer on the device.
  struct Import {
    uint64_t dev{0};
    uint64_t ino{0};
    VkDeviceSize size{0};
    VkBuffer buffer{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    uint64_t last_used{0};
  };
  bool InitImport(const IhsVulkanContext& ctx);
  // |fd| as a buffer, which the shader reads to |end| bytes in, or null.
  VkBuffer ImportFd(int fd, VkDeviceSize end);
  bool CreateImport(int fd, VkDeviceSize size, Import& import);
  void DestroyImport(const Import& import) const;
  // Converts from |source|, with NV12's UV plane in |chroma|.  |imported|:
  // they are the camera's dma-bufs, taken from the queue family outside
  // Vulkan and given back after.
  bool Convert(Slot& slot,
               VkBuffer source,
               VkBuffer chroma,
               uint32_t start,
               uint32_t stride,
               uint32_t chroma_start,
               uint32_t chroma_stride,
               bool imported);
  static void Release(void* release_context);

  const CameraFormat format_;
  const uint32_t width_;
  const uint32_t height_;
  void ChooseGroup(const VkPhysicalDeviceLimits& limits);
  // The conversion shader's workgroup size, in invocations.
  uint32_t group_x_{8};
  uint32_t group_y_{8};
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
  // The camera's dma-bufs, imported.  Only on the stream's thread.
  std::vector<Import> imports_;
  uint64_t tick_{0};
  bool can_import_{false};
  int import_failures_{0};
  // Where the camera's buffers are when Vulkan is not using them.
  uint32_t foreign_family_{VK_QUEUE_FAMILY_EXTERNAL};
  // Whether the engine has taken an image: an engine from before Flutter
  // 3.50 takes the texture and never asks for one.  Under mutex_.
  bool taken_{false};
};

}  // namespace camera_plugin

#endif  // PLUGINS_CAMERA_PIPEWIRE_VK_PREVIEW_H
