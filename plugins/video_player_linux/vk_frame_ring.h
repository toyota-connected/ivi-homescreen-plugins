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
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <flutter_texture_registrar.h>
#include <gst/gst.h>
#include <gst/video/video.h>
#include <ihs/platform_view.h>
#include <vulkan/vulkan.h>

#include "dmabuf_import.h"
#include "group_size.h"

namespace video_player_linux {

// The most a frame may be larger than the picture, in either direction: a
// decoder that delivers whole coding blocks adds less than one, which is at
// most 64 samples.
constexpr uint32_t kMaxFramePadding = 63;

// Video frames as RGBA VkImage textures on the shell's Vulkan device, for the
// Vulkan backends (kFlutterDesktopGpuSurfaceTypeVkImage).  A ring of images:
// the streaming thread has the GPU convert each frame into one the engine is
// not holding, and the raster thread hands the engine the newest.  See
// flutter_texture_registrar.h for the contract this follows.
//
// The conversion (shaders/yuv_to_rgba.comp) reads the frame from a buffer, not
// an image: the decoder's own dma-buf, which then needs no format modifiers,
// or else a copy of the planes.
class VkFrameRing {
 public:
  // nullptr when the active backend is not Vulkan, or setup fails (logged).
  static std::shared_ptr<VkFrameRing> Create(uint32_t width, uint32_t height);

  ~VkFrameRing();
  VkFrameRing(const VkFrameRing&) = delete;
  VkFrameRing& operator=(const VkFrameRing&) = delete;

  // Streaming thread.  Converts |buffer|, an NV12, I420 or column NV12 (see
  // dmabuf_import::IsColumnNv12) frame as |info|
  // describes it (the colors too), into a free image and waits for the GPU,
  // so the image is complete when the caller marks the frame available.
  // False when every image is still held by the engine (the frame is dropped)
  // or the conversion failed.  |balance| is the picture settings, applied in
  // the conversion.
  // The frame may be larger than the images by up to kMaxFramePadding: only
  // its top left, the picture, is read.
  bool Draw(GstBuffer* buffer,
            const GstVideoInfo& info,
            const dmabuf_import::Balance& balance = {});

  // Streaming thread.  The size of the picture from the next Draw on.  Each
  // image takes it when it is drawn to, so the engine may still show one of
  // the size before.
  void SetSize(uint32_t width, uint32_t height);

  // Waits for a shader being compiled in the background (see PipelineFor).
  // For tests, which compare the picture with the hue applied.
  void WaitForPipelines();

  // Raster thread, from the GPU-surface callback: the newest uploaded image,
  // or nullptr before the first one.  Each non-null return is released once
  // through the descriptor's release_callback.
  const FlutterDesktopGpuSurfaceDescriptor* Acquire();

 private:
  struct Fn;
  struct Slot {
    VkImage image{VK_NULL_HANDLE};
    VkDeviceMemory image_memory{VK_NULL_HANDLE};
    VkImageView view{VK_NULL_HANDLE};
    // Holds a frame that is not imported; made when the first one comes.
    VkBuffer staging{VK_NULL_HANDLE};
    VkDeviceMemory staging_memory{VK_NULL_HANDLE};
    uint8_t* mapped{nullptr};
    VkDeviceSize staging_size{0};
    VkDescriptorSet set{VK_NULL_HANDLE};
    VkCommandBuffer cmd{VK_NULL_HANDLE};
    VkFence fence{VK_NULL_HANDLE};
    FlutterDesktopVulkanImage vk_image{};
    FlutterDesktopGpuSurfaceDescriptor descriptor{};
    int engine_refs{0};  // under VkFrameRing::mutex_
    // A submit whose fence wait timed out: the GPU may still be reading the
    // frame or writing the image.  Under VkFrameRing::mutex_.
    bool in_flight{false};
    GstBuffer* held{nullptr};  // the imported frame of that submit
    VkFrameRing* ring{nullptr};
  };

  // Three: the engine keeps the current image until the next one is marked
  // and its GPU work retires, and the contract asks for at least two.
  static constexpr size_t kSlots = 3;

  // What the shader is built for.
  enum class Kind : uint8_t { kI420, kNv12, kColumn };

  // Where the planes of a frame are in a buffer, in bytes.
  struct Layout {
    Kind kind{Kind::kNv12};
    std::array<uint32_t, 3> start{};  // Y, U and V (as U when interleaved)
    uint32_t y_stride{0};
    uint32_t uv_stride{0};
    uint32_t uv_step{0};  // from one U to the next: 2 when interleaved
    // Column NV12: the strides are from one column to the next.
  };
  // The buffers the planes are in: the same one twice unless column NV12 came
  // with a buffer a plane.
  struct Source {
    VkBuffer luma{VK_NULL_HANDLE};
    VkBuffer chroma{VK_NULL_HANDLE};
  };
  // A dma-buf of the decoder's as a buffer on the device.
  struct Import {
    uint64_t dev{0};
    uint64_t ino{0};
    VkBuffer buffer{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    VkDeviceSize size{0};
    uint64_t last_used{0};
    // Set when the decoder frees the memory (any thread).
    std::shared_ptr<std::atomic<bool>> gone;
  };

  VkFrameRing(uint32_t width, uint32_t height);
  bool Init();
  bool InitImport(const IhsVulkanContext& ctx);
  bool InitPipeline();
  // Compiles one conversion; null when it could not be created.  Uses only
  // what Init set up, so it may run beside the streaming thread.
  VkPipeline BuildPipeline(Kind kind, bool hue) const;
  // The pipeline to convert with, or null when it could not be created.  The
  // one without a hue is compiled here, on the first frame.  The one with a
  // hue is compiled on a thread of its own when a hue is first set, and until
  // it is ready the frames get the pipeline without: |with_hue| says which
  // was returned, since the two take different constants.
  VkPipeline PipelineFor(Kind kind, bool hue, bool* with_hue);
  bool InitSlot(Slot& slot);
  // The image, of the picture's size, in place of the one |slot| has.  Only for
  // a slot nothing uses.
  bool MakeImage(Slot& slot);
  void FreeImage(Slot& slot);
  void FreeStaging(Slot& slot);
  bool InitStaging(Slot& slot, Kind kind, VkDeviceSize size);
  // A slot neither the engine nor the GPU uses, or -1.
  int FreeSlot();
  // The frame's dma-bufs as buffers, or false when it has to be copied.
  bool ImportFrame(GstBuffer* buffer,
                   const GstVideoInfo& info,
                   Layout& layout,
                   Source& source);
  bool ImportColumns(GstBuffer* buffer,
                     const GstVideoInfo& info,
                     Layout& layout,
                     Source& source);
  // A dma-buf as a buffer, of which the first |end| bytes are read; null when
  // it is too small or the device refuses it.
  VkBuffer ImportMemory(GstMemory* memory, uint64_t end);
  void LogImport(const GstVideoInfo& info);
  // |size| is the whole dma-buf, of which the first |end| bytes are read.
  bool CreateImport(int fd,
                    VkDeviceSize size,
                    VkDeviceSize end,
                    Import& import);
  void DestroyImport(const Import& import);
  bool CopyFrame(GstBuffer* buffer,
                 const GstVideoInfo& info,
                 Slot& slot,
                 Layout& layout);
  // |held| is the frame when |source| is its own memory, else null.
  bool Convert(Slot& slot,
               const Source& source,
               const Layout& layout,
               const GstVideoColorimetry& color,
               const dmabuf_import::Balance& balance,
               GstBuffer* held);
  static void Release(void* release_context);

  // The picture's size.  Streaming thread only.
  uint32_t width_;
  uint32_t height_;
  std::unique_ptr<Fn> fn_;
  VkPhysicalDevice physical_device_{VK_NULL_HANDLE};
  VkDevice device_{VK_NULL_HANDLE};
  VkQueue queue_{VK_NULL_HANDLE};
  uint32_t queue_family_{0};
  VkCommandPool pool_{VK_NULL_HANDLE};
  VkDescriptorSetLayout set_layout_{VK_NULL_HANDLE};
  VkDescriptorPool set_pool_{VK_NULL_HANDLE};
  VkPipelineLayout pipeline_layout_{VK_NULL_HANDLE};
  enum class PipelineState : uint8_t { kNone, kBuilding, kReady, kFailed };
  struct Pipeline {
    // Written before |state| becomes kReady, and not after.
    VkPipeline pipeline{VK_NULL_HANDLE};
    std::atomic<PipelineState> state{PipelineState::kNone};
    // Compiles a hue pipeline.  Joined before the ring's Vulkan objects go.
    std::thread builder;
  };
  static constexpr size_t kKinds = 3;
  // One for each Kind, then the same with a hue setting.
  std::array<Pipeline, 2 * kKinds> pipelines_{};
  GroupSize group_{};

  // Streaming thread only.
  static constexpr size_t kMaxImports = 32;
  std::vector<Import> imports_;
  bool can_import_{false};
  uint32_t foreign_family_{VK_QUEUE_FAMILY_EXTERNAL};
  int import_failures_{0};
  uint64_t tick_{0};
  bool logged_import_{false};
  bool logged_copy_{false};

  std::array<Slot, kSlots> slots_{};

  std::mutex mutex_;
  int current_{-1};  // newest uploaded slot, under mutex_
};

}  // namespace video_player_linux
