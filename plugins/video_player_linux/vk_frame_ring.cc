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

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <type_traits>

#include <gst/allocators/gstdmabuf.h>

#include "dmabuf_import.h"
#include "group_size.h"
#include "logging/logging.h"

namespace video_player_linux {

namespace {

// How long a conversion may take before the frame is given up on.  It is one
// small dispatch; this only bounds a wedged queue.  It runs inside
// TextureBeginWork/EndWork, and shutdown waits at most 500 ms for open work, so
// stay well below that.
constexpr uint64_t kConvertTimeoutNs = 200'000'000;
// How long teardown waits for a conversion that timed out.
constexpr uint64_t kTeardownWaitNs = 1'000'000'000;
// Frames in a row that cannot be imported before it is no longer tried.
constexpr int kMaxImportFailures = 10;

constexpr uint32_t kNv12Shader[] =
#include "shaders/nv12_to_rgba.inc"
    ;
constexpr uint32_t kI420Shader[] =
#include "shaders/i420_to_rgba.inc"
    ;
// The same, with the terms a hue setting needs.
constexpr uint32_t kNv12HueShader[] =
#include "shaders/nv12_hue_to_rgba.inc"
    ;
constexpr uint32_t kI420HueShader[] =
#include "shaders/i420_hue_to_rgba.inc"
    ;
constexpr uint32_t kColumnShader[] =
#include "shaders/column_to_rgba.inc"
    ;
constexpr uint32_t kColumnHueShader[] =
#include "shaders/column_hue_to_rgba.inc"
    ;

// What the shader reads at once: where a plane starts and its stride have to
// be multiples of it.
constexpr uint32_t kReadSize = 16;

// How wide a column of column NV12 is.
constexpr uint32_t kColumnBytes = 128;

// The shader's push constants.
struct Params {
  std::array<float, 4> base;
  float y;
  float v_r;
  float u_g;
  float v_g;
  float u_b;
  float u_r;
  float v_b;
  uint32_t unused;  // the shader's |size| starts at a multiple of 8
  std::array<uint32_t, 2> size;
  uint32_t y_start;
  uint32_t y_stride;
  uint32_t u_start;
  uint32_t v_start;
  uint32_t uv_stride;
};
// What every Vulkan device takes.
static_assert(sizeof(Params) <= 128);

GQuark BufferQuark() {
  static const GQuark quark =
      g_quark_from_static_string("video-player-vulkan-buffer");
  return quark;
}

// Marks an import's memory as freed by the decoder.  |data| is the import's
// flag, owned by the memory's qdata.
void OnMemoryFreed(gpointer data) {
  auto* gone = static_cast<std::shared_ptr<std::atomic<bool>>*>(data);
  (*gone)->store(true);
  delete gone;
}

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
  PFN_vkCreateImageView CreateImageView;
  PFN_vkDestroyImageView DestroyImageView;
  PFN_vkCreateDescriptorSetLayout CreateDescriptorSetLayout;
  PFN_vkDestroyDescriptorSetLayout DestroyDescriptorSetLayout;
  PFN_vkCreateDescriptorPool CreateDescriptorPool;
  PFN_vkDestroyDescriptorPool DestroyDescriptorPool;
  PFN_vkAllocateDescriptorSets AllocateDescriptorSets;
  PFN_vkUpdateDescriptorSets UpdateDescriptorSets;
  PFN_vkCreateShaderModule CreateShaderModule;
  PFN_vkDestroyShaderModule DestroyShaderModule;
  PFN_vkCreatePipelineLayout CreatePipelineLayout;
  PFN_vkDestroyPipelineLayout DestroyPipelineLayout;
  PFN_vkCreateComputePipelines CreateComputePipelines;
  PFN_vkDestroyPipeline DestroyPipeline;
  PFN_vkCmdBindPipeline CmdBindPipeline;
  PFN_vkCmdBindDescriptorSets CmdBindDescriptorSets;
  PFN_vkCmdPushConstants CmdPushConstants;
  PFN_vkCmdDispatch CmdDispatch;
  PFN_vkCreateFence CreateFence;
  PFN_vkDestroyFence DestroyFence;
  PFN_vkResetFences ResetFences;
  PFN_vkWaitForFences WaitForFences;
  PFN_vkGetFenceStatus GetFenceStatus;
  PFN_vkQueueSubmit QueueSubmit;
  // Only for importing dma-bufs; may be null.
  PFN_vkGetMemoryFdPropertiesKHR GetMemoryFdPropertiesKHR;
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
  const auto device_properties =
      reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
          instance_fn("vkGetPhysicalDeviceProperties"));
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
  IHS_VP_DEVICE_FN(CreateImageView);
  IHS_VP_DEVICE_FN(DestroyImageView);
  IHS_VP_DEVICE_FN(CreateDescriptorSetLayout);
  IHS_VP_DEVICE_FN(DestroyDescriptorSetLayout);
  IHS_VP_DEVICE_FN(CreateDescriptorPool);
  IHS_VP_DEVICE_FN(DestroyDescriptorPool);
  IHS_VP_DEVICE_FN(AllocateDescriptorSets);
  IHS_VP_DEVICE_FN(UpdateDescriptorSets);
  IHS_VP_DEVICE_FN(CreateShaderModule);
  IHS_VP_DEVICE_FN(DestroyShaderModule);
  IHS_VP_DEVICE_FN(CreatePipelineLayout);
  IHS_VP_DEVICE_FN(DestroyPipelineLayout);
  IHS_VP_DEVICE_FN(CreateComputePipelines);
  IHS_VP_DEVICE_FN(DestroyPipeline);
  IHS_VP_DEVICE_FN(CmdBindPipeline);
  IHS_VP_DEVICE_FN(CmdBindDescriptorSets);
  IHS_VP_DEVICE_FN(CmdPushConstants);
  IHS_VP_DEVICE_FN(CmdDispatch);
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

  const auto queue_families =
      reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
          gipa(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
  uint32_t family_count = 0;
  std::vector<VkQueueFamilyProperties> families;
  if (queue_families != nullptr) {
    queue_families(physical_device_, &family_count, nullptr);
    families.resize(family_count);
    queue_families(physical_device_, &family_count, families.data());
  }
  if (queue_family_ >= families.size() ||
      (families[queue_family_].queueFlags & VK_QUEUE_COMPUTE_BIT) == 0) {
    ihs::log::error("[VideoPlayer] the Vulkan queue runs no compute shaders");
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
  {
    VkPhysicalDeviceProperties props{};
    device_properties(physical_device_, &props);
    const auto& limits = props.limits;
    group_ = ChooseGroupSize(
        props.vendorID, props.deviceName,
        {limits.maxComputeWorkGroupInvocations,
         limits.maxComputeWorkGroupSize[0], limits.maxComputeWorkGroupSize[1]},
        std::getenv("VIDEO_PLAYER_VK_GROUP"));
  }
  if (!InitPipeline()) {
    return false;  // the destructor frees what was made
  }
  for (auto& slot : slots_) {
    if (!InitSlot(slot)) {
      return false;
    }
  }
  can_import_ = InitImport(ctx);
  ihs::log::info(
      "[VideoPlayer] Vulkan textures: {}x{} RGBA, {} images, converted on the "
      "GPU in groups of {}x{} ({}); dma-buf import {}",
      width_, height_, kSlots, group_.x, group_.y, group_.why,
      can_import_ ? "on" : "off");
  return true;
}

bool VkFrameRing::InitPipeline() {
  auto& f = *fn_;
  std::array<VkDescriptorSetLayoutBinding, 3> bindings{};
  bindings[0].binding = 0;
  bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  bindings[0].descriptorCount = 1;
  bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
  bindings[1] = bindings[0];
  bindings[1].binding = 1;
  bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  bindings[2] = bindings[0];
  bindings[2].binding = 2;  // the chroma, for column NV12
  VkDescriptorSetLayoutCreateInfo set_info{};
  set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
  set_info.bindingCount = static_cast<uint32_t>(bindings.size());
  set_info.pBindings = bindings.data();

  const std::array<VkDescriptorPoolSize, 2> sizes{{
      {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, static_cast<uint32_t>(2 * kSlots)},
      {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, static_cast<uint32_t>(kSlots)},
  }};
  VkDescriptorPoolCreateInfo pool_info{};
  pool_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
  pool_info.maxSets = static_cast<uint32_t>(kSlots);
  pool_info.poolSizeCount = static_cast<uint32_t>(sizes.size());
  pool_info.pPoolSizes = sizes.data();
  if (f.CreateDescriptorSetLayout(device_, &set_info, nullptr, &set_layout_) !=
          VK_SUCCESS ||
      f.CreateDescriptorPool(device_, &pool_info, nullptr, &set_pool_) !=
          VK_SUCCESS) {
    ihs::log::error("[VideoPlayer] descriptor setup failed");
    return false;
  }

  const VkPushConstantRange range{VK_SHADER_STAGE_COMPUTE_BIT, 0,
                                  sizeof(Params)};
  VkPipelineLayoutCreateInfo layout_info{};
  layout_info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
  layout_info.setLayoutCount = 1;
  layout_info.pSetLayouts = &set_layout_;
  layout_info.pushConstantRangeCount = 1;
  layout_info.pPushConstantRanges = &range;
  if (f.CreatePipelineLayout(device_, &layout_info, nullptr,
                             &pipeline_layout_) != VK_SUCCESS) {
    ihs::log::error("[VideoPlayer] vkCreatePipelineLayout failed");
    return false;
  }
  return true;
}

// Compiling takes most of a second on a small GPU, so only the format in use,
// and the hue variant only once a hue is set.  That one must not hold up the
// streaming thread, which would freeze the picture for as long: it is compiled
// on a thread of its own, and the hue shows when it is ready.
VkPipeline VkFrameRing::PipelineFor(const Kind kind,
                                    const bool hue,
                                    bool* with_hue) {
  *with_hue = false;
  const auto index = static_cast<size_t>(kind);
  auto& plain = pipelines_[index];
  if (plain.state.load(std::memory_order_acquire) == PipelineState::kNone) {
    plain.pipeline = BuildPipeline(kind, false);
    plain.state.store(plain.pipeline != VK_NULL_HANDLE ? PipelineState::kReady
                                                       : PipelineState::kFailed,
                      std::memory_order_release);
  }
  if (!hue || plain.pipeline == VK_NULL_HANDLE) {
    return plain.pipeline;
  }
  auto& entry = pipelines_[index + kKinds];
  switch (entry.state.load(std::memory_order_acquire)) {
    case PipelineState::kReady:
      *with_hue = true;
      return entry.pipeline;
    case PipelineState::kNone:
      entry.state.store(PipelineState::kBuilding, std::memory_order_release);
      entry.builder = std::thread([this, &entry, kind] {
        entry.pipeline = BuildPipeline(kind, true);
        if (entry.pipeline == VK_NULL_HANDLE) {
          ihs::log::warn(
              "[VideoPlayer] Vulkan: no hue shader; the hue setting is "
              "left out");
        }
        entry.state.store(entry.pipeline != VK_NULL_HANDLE
                              ? PipelineState::kReady
                              : PipelineState::kFailed,
                          std::memory_order_release);
      });
      break;
    case PipelineState::kBuilding:
    case PipelineState::kFailed:
      break;
  }
  return plain.pipeline;
}

void VkFrameRing::WaitForPipelines() {
  for (auto& entry : pipelines_) {
    if (entry.builder.joinable()) {
      entry.builder.join();
    }
  }
}

VkPipeline VkFrameRing::BuildPipeline(const Kind kind, const bool hue) const {
  const auto& f = *fn_;
  VkShaderModuleCreateInfo module_info{};
  module_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  const auto use = [&module_info](const auto& code) {
    module_info.codeSize = sizeof(code);
    module_info.pCode = code;
  };
  switch (kind) {
    case Kind::kI420:
      hue ? use(kI420HueShader) : use(kI420Shader);
      break;
    case Kind::kNv12:
      hue ? use(kNv12HueShader) : use(kNv12Shader);
      break;
    case Kind::kColumn:
      hue ? use(kColumnHueShader) : use(kColumnShader);
      break;
  }
  VkShaderModule shader = VK_NULL_HANDLE;
  if (f.CreateShaderModule(device_, &module_info, nullptr, &shader) !=
      VK_SUCCESS) {
    ihs::log::error("[VideoPlayer] vkCreateShaderModule failed");
    return VK_NULL_HANDLE;
  }
  VkComputePipelineCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
  info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  info.stage.module = shader;
  info.stage.pName = "main";
  const std::array<VkSpecializationMapEntry, 2> entries{{
      {0, offsetof(GroupSize, x), sizeof(uint32_t)},
      {1, offsetof(GroupSize, y), sizeof(uint32_t)},
  }};
  const VkSpecializationInfo constants{static_cast<uint32_t>(entries.size()),
                                       entries.data(), sizeof(group_), &group_};
  info.stage.pSpecializationInfo = &constants;
  info.layout = pipeline_layout_;
  VkPipeline pipeline = VK_NULL_HANDLE;
  if (f.CreateComputePipelines(device_, VK_NULL_HANDLE, 1, &info, nullptr,
                               &pipeline) != VK_SUCCESS) {
    ihs::log::error("[VideoPlayer] vkCreateComputePipelines failed");
    pipeline = VK_NULL_HANDLE;
  }
  f.DestroyShaderModule(device_, shader, nullptr);
  return pipeline;
}

bool VkFrameRing::InitImport(const IhsVulkanContext& ctx) {
  const char* env = std::getenv("VIDEO_PLAYER_DMABUF");
  if (env != nullptr && std::string_view(env) == "0") {
    return false;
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
    return false;
  }
  if (enabled(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME)) {
    foreign_family_ = VK_QUEUE_FAMILY_FOREIGN_EXT;
  }
  const auto gipa =
      reinterpret_cast<PFN_vkGetInstanceProcAddr>(ctx.get_instance_proc_addr);
  const auto instance = static_cast<VkInstance>(ctx.instance);
  const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(
      gipa(instance, "vkGetDeviceProcAddr"));
  const auto properties =
      reinterpret_cast<PFN_vkGetPhysicalDeviceExternalBufferProperties>(
          gipa(instance, "vkGetPhysicalDeviceExternalBufferProperties"));
  fn_->GetMemoryFdPropertiesKHR =
      reinterpret_cast<PFN_vkGetMemoryFdPropertiesKHR>(
          gdpa(device_, "vkGetMemoryFdPropertiesKHR"));
  if (properties == nullptr || fn_->GetMemoryFdPropertiesKHR == nullptr) {
    return false;
  }
  VkPhysicalDeviceExternalBufferInfo want{};
  want.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_BUFFER_INFO;
  want.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  want.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
  VkExternalBufferProperties got{};
  got.sType = VK_STRUCTURE_TYPE_EXTERNAL_BUFFER_PROPERTIES;
  properties(physical_device_, &want, &got);
  return (got.externalMemoryProperties.externalMemoryFeatures &
          VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT) != 0;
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

// |bytes| rounded up to what the shader reads at once.
constexpr uint32_t Aligned(const uint32_t bytes) {
  return (bytes + kReadSize - 1) & ~(kReadSize - 1);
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
  VkDescriptorSetAllocateInfo set_info{};
  set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  set_info.descriptorPool = set_pool_;
  set_info.descriptorSetCount = 1;
  set_info.pSetLayouts = &set_layout_;
  if (f.AllocateDescriptorSets(device_, &set_info, &slot.set) != VK_SUCCESS) {
    ihs::log::error("[VideoPlayer] descriptor set allocation failed");
    return false;
  }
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
  slot.vk_image.format = VK_FORMAT_R8G8B8A8_UNORM;
  slot.descriptor.struct_size = sizeof(FlutterDesktopGpuSurfaceDescriptor);
  slot.descriptor.handle = &slot.vk_image;
  slot.descriptor.format = kFlutterDesktopPixelFormatRGBA8888;
  slot.descriptor.release_callback = &VkFrameRing::Release;
  slot.descriptor.release_context = &slot;
  return MakeImage(slot);
}

bool VkFrameRing::MakeImage(Slot& slot) {
  auto& f = *fn_;
  FreeImage(slot);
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
  image_info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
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

  VkImageViewCreateInfo view_info{};
  view_info.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
  view_info.image = slot.image;
  view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
  view_info.format = VK_FORMAT_R8G8B8A8_UNORM;
  view_info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  if (f.CreateImageView(device_, &view_info, nullptr, &slot.view) !=
      VK_SUCCESS) {
    ihs::log::error("[VideoPlayer] vkCreateImageView failed");
    return false;
  }
  VkDescriptorImageInfo target{};
  target.imageView = slot.view;
  target.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
  VkWriteDescriptorSet write{};
  write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  write.dstSet = slot.set;
  write.dstBinding = 1;
  write.descriptorCount = 1;
  write.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
  write.pImageInfo = &target;
  f.UpdateDescriptorSets(device_, 1, &write, 0, nullptr);

  slot.vk_image.image = HandleBits(slot.image);
  slot.descriptor.width = width_;
  slot.descriptor.height = height_;
  slot.descriptor.visible_width = width_;
  slot.descriptor.visible_height = height_;
  return true;
}

void VkFrameRing::FreeImage(Slot& slot) {
  auto& f = *fn_;
  slot.descriptor.width = 0;  // no image of any size
  if (slot.view != VK_NULL_HANDLE) {
    f.DestroyImageView(device_, slot.view, nullptr);
    slot.view = VK_NULL_HANDLE;
  }
  if (slot.image != VK_NULL_HANDLE) {
    f.DestroyImage(device_, slot.image, nullptr);
    slot.image = VK_NULL_HANDLE;
  }
  if (slot.image_memory != VK_NULL_HANDLE) {
    f.FreeMemory(device_, slot.image_memory, nullptr);
    slot.image_memory = VK_NULL_HANDLE;
  }
}

void VkFrameRing::FreeStaging(Slot& slot) {
  auto& f = *fn_;
  if (slot.staging != VK_NULL_HANDLE) {
    f.DestroyBuffer(device_, slot.staging, nullptr);
    slot.staging = VK_NULL_HANDLE;
  }
  if (slot.staging_memory != VK_NULL_HANDLE) {
    f.FreeMemory(device_, slot.staging_memory, nullptr);  // unmaps too
    slot.staging_memory = VK_NULL_HANDLE;
  }
  slot.mapped = nullptr;
  slot.staging_size = 0;
}

void VkFrameRing::SetSize(const uint32_t width, const uint32_t height) {
  width_ = width;
  height_ = height;
}

bool VkFrameRing::InitStaging(Slot& slot,
                              const Kind kind,
                              const VkDeviceSize size) {
  auto& f = *fn_;
  VkPhysicalDeviceMemoryProperties props{};
  f.GetPhysicalDeviceMemoryProperties(physical_device_, &props);
  VkBufferCreateInfo buffer_info{};
  buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  // Y, then U and V at half the size, each row a multiple of kReadSize.
  // U and V take the most apart.
  const VkDeviceSize chroma_row = Aligned((width_ + 1) / 2);
  buffer_info.size = VkDeviceSize{Aligned(width_)} * height_ +
                     2 * chroma_row * ((height_ + 1) / 2);
  if (kind == Kind::kColumn) {
    buffer_info.size = std::max(buffer_info.size, size);
  }
  if (slot.mapped != nullptr && buffer_info.size <= slot.staging_size) {
    return true;
  }
  FreeStaging(slot);  // none, too small, or one that failed part way
  buffer_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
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
  slot.staging_size = buffer_info.size;
  return true;
}

VkFrameRing::~VkFrameRing() {
  // A hue shader may still be compiling, with the device and the layout.
  WaitForPipelines();
  auto& f = *fn_;
  if (device_ == VK_NULL_HANDLE) {
    return;
  }
  // The engine released every frame before the texture's unregistration
  // completed, which is what destroys this ring.  A conversion whose wait timed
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
    if (slot.held != nullptr) {
      gst_buffer_unref(slot.held);
    }
    if (slot.fence != VK_NULL_HANDLE) {
      f.DestroyFence(device_, slot.fence, nullptr);
    }
    FreeStaging(slot);
    FreeImage(slot);
  }
  if (leaked) {
    ihs::log::error(
        "[VideoPlayer] Vulkan conversion still running at teardown; its "
        "buffers are left allocated");
    return;
  }
  for (const Import& import : imports_) {
    DestroyImport(import);
  }
  for (const auto& entry : pipelines_) {
    if (entry.pipeline != VK_NULL_HANDLE) {
      f.DestroyPipeline(device_, entry.pipeline, nullptr);
    }
  }
  if (pipeline_layout_ != VK_NULL_HANDLE) {
    f.DestroyPipelineLayout(device_, pipeline_layout_, nullptr);
  }
  if (set_pool_ != VK_NULL_HANDLE) {
    f.DestroyDescriptorPool(device_, set_pool_, nullptr);  // frees the sets
  }
  if (set_layout_ != VK_NULL_HANDLE) {
    f.DestroyDescriptorSetLayout(device_, set_layout_, nullptr);
  }
  if (pool_ != VK_NULL_HANDLE) {
    f.DestroyCommandPool(device_, pool_, nullptr);  // frees the buffers
  }
}

int VkFrameRing::FreeSlot() {
  std::scoped_lock lock(mutex_);
  int free = -1;
  for (int i = 0; i < static_cast<int>(kSlots); ++i) {
    Slot& slot = slots_[static_cast<size_t>(i)];
    // A conversion that timed out is over once its fence has signaled; until
    // then the frame, the image and the command buffer are the GPU's.
    if (slot.in_flight &&
        fn_->GetFenceStatus(device_, slot.fence) == VK_SUCCESS) {
      slot.in_flight = false;
      gst_clear_buffer(&slot.held);
    }
    if (free < 0 && i != current_ && slot.engine_refs == 0 && !slot.in_flight) {
      free = i;
    }
  }
  return free;
}

bool VkFrameRing::Draw(GstBuffer* buffer,
                       const GstVideoInfo& info,
                       const dmabuf_import::Balance& balance) {
  const GstVideoFormat format = GST_VIDEO_INFO_FORMAT(&info);
  // A frame may be larger than the picture: a decoder that delivers whole
  // coding blocks pads it at the right and bottom.  Each plane is read from
  // where the frame has it, for the picture's size, so the padding is never
  // touched.
  const auto frame_width = static_cast<uint32_t>(GST_VIDEO_INFO_WIDTH(&info));
  const auto frame_height = static_cast<uint32_t>(GST_VIDEO_INFO_HEIGHT(&info));
  const bool column = dmabuf_import::IsColumnNv12(format);
  if ((format != GST_VIDEO_FORMAT_NV12 && format != GST_VIDEO_FORMAT_I420 &&
       !column) ||
      frame_width < width_ || frame_width - width_ > kMaxFramePadding ||
      frame_height < height_ || frame_height - height_ > kMaxFramePadding) {
    return false;
  }
  const int index = FreeSlot();
  if (index < 0) {
    return false;  // every other image is held or being written: drop it
  }
  Slot& slot = slots_[static_cast<size_t>(index)];
  // Free: neither the engine nor the GPU has any use for its image.
  if ((slot.descriptor.width != width_ || slot.descriptor.height != height_) &&
      !MakeImage(slot)) {
    return false;
  }

  Layout layout;
  layout.kind = column                            ? Kind::kColumn
                : format == GST_VIDEO_FORMAT_NV12 ? Kind::kNv12
                                                  : Kind::kI420;
  layout.uv_step = layout.kind == Kind::kI420 ? 1 : 2;
  const GstVideoColorimetry& color = GST_VIDEO_INFO_COLORIMETRY(&info);
  bool ok = false;
  Source source;
  if (column ? ImportColumns(buffer, info, layout, source)
             : ImportFrame(buffer, info, layout, source)) {
    ok = Convert(slot, source, layout, color, balance, buffer);
  } else {
    ok = CopyFrame(buffer, info, slot, layout) &&
         Convert(slot, {slot.staging, slot.staging}, layout, color, balance,
                 nullptr);
  }
  if (ok) {
    std::scoped_lock lock(mutex_);
    current_ = index;
  }
  return ok;
}

bool VkFrameRing::ImportFrame(GstBuffer* buffer,
                              const GstVideoInfo& info,
                              Layout& layout,
                              Source& source) {
  // One dma-buf with all the planes, which is what a decoder hands over.
  if (!can_import_ || gst_buffer_n_memory(buffer) != 1) {
    return false;
  }
  GstMemory* memory = gst_buffer_peek_memory(buffer, 0);

  // Each plane's place: GstVideoMeta when the decoder padded or offset its
  // planes, the negotiated layout otherwise.
  const GstVideoMeta* meta = gst_buffer_get_video_meta(buffer);
  const bool nv12 = layout.uv_step == 2;
  std::array<uint64_t, 3> start{};
  std::array<uint64_t, 3> stride{};
  const uint64_t cw = (width_ + 1) / 2;
  const uint64_t ch = (height_ + 1) / 2;
  uint64_t end = 0;
  for (guint p = 0; p < (nv12 ? 2U : 3U); ++p) {
    const gint plane_stride = meta != nullptr
                                  ? meta->stride[p]
                                  : GST_VIDEO_INFO_PLANE_STRIDE(&info, p);
    const uint64_t offset = meta != nullptr
                                ? meta->offset[p]
                                : GST_VIDEO_INFO_PLANE_OFFSET(&info, p);
    const uint64_t row = p == 0 ? width_ : cw * layout.uv_step;
    const uint64_t rows = p == 0 ? height_ : ch;
    if (plane_stride < 0 || static_cast<uint64_t>(plane_stride) < row ||
        offset > UINT32_MAX) {
      return false;
    }
    stride[p] = static_cast<uint64_t>(plane_stride);
    start[p] = memory->offset + offset;
    end = std::max(end, start[p] + stride[p] * (rows - 1) + row);
  }
  if (nv12) {
    start[2] = start[1];
  } else if (stride[1] != stride[2]) {
    return false;
  }
  for (const uint64_t v :
       {start[0], start[1], start[2], stride[0], stride[1]}) {
    if (v % kReadSize != 0) {
      return false;
    }
  }
  source.luma = source.chroma = ImportMemory(memory, end);
  if (source.luma == VK_NULL_HANDLE) {
    return false;
  }
  for (size_t p = 0; p < start.size(); ++p) {
    layout.start[p] = static_cast<uint32_t>(start[p]);
  }
  layout.y_stride = static_cast<uint32_t>(stride[0]);
  layout.uv_stride = static_cast<uint32_t>(stride[1]);
  LogImport(info);
  return true;
}

bool VkFrameRing::ImportColumns(GstBuffer* buffer,
                                const GstVideoInfo& info,
                                Layout& layout,
                                Source& source) {
  const guint memories = gst_buffer_n_memory(buffer);
  if (!can_import_ || memories < 1 || memories > 2) {
    return false;
  }
  const bool split = memories == 2;
  const GstVideoMeta* meta = gst_buffer_get_video_meta(buffer);
  const dmabuf_import::ColumnLayout columns = dmabuf_import::ColumnNv12Layout(
      GST_VIDEO_INFO_WIDTH(&info), GST_VIDEO_INFO_HEIGHT(&info),
      meta != nullptr ? GST_VIDEO_TILE_Y_TILES(meta->stride[0]) : 0, split);
  // Rows a column, and from one column to the next.
  const auto rows = [&columns](const size_t p) {
    return static_cast<uint64_t>(columns.rows[p]);
  };
  const auto width = static_cast<uint64_t>(columns.columns_width);
  const std::array<uint64_t, 2> pitch = {kColumnBytes * rows(0),
                                         kColumnBytes * rows(split ? 1 : 0)};
  std::array<uint64_t, 2> start{};
  for (guint p = 0; p < 2; ++p) {
    start[p] = gst_buffer_peek_memory(buffer, split ? p : 0)->offset +
               static_cast<uint64_t>(columns.offset[p]);
    if (start[p] % kReadSize != 0 || start[p] > UINT32_MAX ||
        pitch[p] > UINT32_MAX) {
      return false;
    }
  }
  // Every column is whole, the last one too.
  source.luma =
      ImportMemory(gst_buffer_peek_memory(buffer, 0),
                   gst_buffer_peek_memory(buffer, 0)->offset + width * rows(0));
  source.chroma = split && source.luma != VK_NULL_HANDLE
                      ? ImportMemory(gst_buffer_peek_memory(buffer, 1),
                                     start[1] + width * rows(1))
                      : source.luma;
  if (source.luma == VK_NULL_HANDLE || source.chroma == VK_NULL_HANDLE) {
    return false;
  }
  layout.start = {static_cast<uint32_t>(start[0]),
                  static_cast<uint32_t>(start[1]),
                  static_cast<uint32_t>(start[1])};
  layout.y_stride = static_cast<uint32_t>(pitch[0]);
  layout.uv_stride = static_cast<uint32_t>(pitch[1]);
  LogImport(info);
  return true;
}

void VkFrameRing::LogImport(const GstVideoInfo& info) {
  if (!logged_import_) {
    logged_import_ = true;
    ihs::log::info(
        "[VideoPlayer] Vulkan: reading the decoder's {} frames in place",
        GST_VIDEO_INFO_NAME(&info));
  }
}

VkBuffer VkFrameRing::ImportMemory(GstMemory* memory, const uint64_t end) {
  if (!gst_is_dmabuf_memory(memory)) {
    return VK_NULL_HANDLE;
  }
  const int fd = gst_dmabuf_memory_get_fd(memory);
  struct stat st {};
  const off_t held = lseek(fd, 0, SEEK_END);
  if (held <= 0 || fstat(fd, &st) != 0) {
    return VK_NULL_HANDLE;
  }
  // The shader reads what it is told to, so nothing may reach past the end.
  const uint64_t size = static_cast<uint64_t>(held) & ~uint64_t{kReadSize - 1};
  if (end > size || size > UINT32_MAX) {
    return VK_NULL_HANDLE;
  }

  // Buffers on memory the decoder has freed (a new pool, a flush) pin it.
  // The GPU is done with every one unless a conversion timed out.
  const bool idle = std::none_of(slots_.begin(), slots_.end(),
                                 [](const Slot& s) { return s.in_flight; });
  if (idle) {
    for (auto it = imports_.begin(); it != imports_.end();) {
      if (it->gone->load()) {
        DestroyImport(*it);
        it = imports_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (Import& import : imports_) {
    if (import.dev == static_cast<uint64_t>(st.st_dev) &&
        import.ino == static_cast<uint64_t>(st.st_ino) && import.size == size &&
        !import.gone->load()) {
      import.last_used = ++tick_;
      return import.buffer;
    }
  }
  if (imports_.size() >= kMaxImports) {
    if (!idle) {
      return VK_NULL_HANDLE;
    }
    const auto oldest = std::min_element(imports_.begin(), imports_.end(),
                                         [](const Import& a, const Import& b) {
                                           return a.last_used < b.last_used;
                                         });
    DestroyImport(*oldest);
    imports_.erase(oldest);
  }

  Import import;
  if (!CreateImport(fd, size, end, import)) {
    DestroyImport(import);
    if (++import_failures_ >= kMaxImportFailures) {
      ihs::log::warn("[VideoPlayer] dma-buf import disabled for this player");
      can_import_ = false;
    }
    return VK_NULL_HANDLE;
  }
  import_failures_ = 0;
  import.dev = static_cast<uint64_t>(st.st_dev);
  import.ino = static_cast<uint64_t>(st.st_ino);
  import.size = size;
  import.last_used = ++tick_;
  import.gone = std::make_shared<std::atomic<bool>>(false);
  // Replaces (and so marks gone) an older entry for the same memory.
  gst_mini_object_set_qdata(GST_MINI_OBJECT_CAST(memory), BufferQuark(),
                            new std::shared_ptr<std::atomic<bool>>(import.gone),
                            OnMemoryFreed);
  imports_.push_back(std::move(import));
  return imports_.back().buffer;
}

bool VkFrameRing::CreateImport(const int fd,
                               const VkDeviceSize size,
                               const VkDeviceSize end,
                               Import& import) {
  auto& f = *fn_;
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
  VkResult rc = f.CreateBuffer(device_, &buffer_info, nullptr, &import.buffer);
  if (rc == VK_SUCCESS) {
    rc = f.GetMemoryFdPropertiesKHR(
        device_, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT, fd, &fd_props);
  }
  if (rc != VK_SUCCESS) {
    ihs::log::warn("[VideoPlayer] dma-buf import failed ({}); copying instead",
                   static_cast<int>(rc));
    return false;
  }
  VkMemoryRequirements req{};
  f.GetBufferMemoryRequirements(device_, import.buffer, &req);
  // Some devices want more memory than the buffer's size (V3D 256 bytes), and
  // the dma-buf has no more.  Then only what is read.
  const VkDeviceSize needed =
      (end + kReadSize - 1) & ~VkDeviceSize{kReadSize - 1};
  if (req.size > size && needed < size) {
    f.DestroyBuffer(device_, import.buffer, nullptr);
    import.buffer = VK_NULL_HANDLE;
    buffer_info.size = needed;
    rc = f.CreateBuffer(device_, &buffer_info, nullptr, &import.buffer);
    if (rc != VK_SUCCESS) {
      return false;
    }
    f.GetBufferMemoryRequirements(device_, import.buffer, &req);
  }
  VkPhysicalDeviceMemoryProperties props{};
  f.GetPhysicalDeviceMemoryProperties(physical_device_, &props);
  const int32_t type =
      FindMemoryType(props, req.memoryTypeBits & fd_props.memoryTypeBits, 0);
  // On success the device owns the descriptor it is given.
  const int own = type < 0 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (own < 0) {
    ihs::log::warn("[VideoPlayer] dma-buf import: no memory type; copying");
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
  dedicated.buffer = import.buffer;
  VkMemoryAllocateInfo alloc{};
  alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc.pNext = &dedicated;
  alloc.allocationSize = req.size;
  alloc.memoryTypeIndex = static_cast<uint32_t>(type);
  rc = f.AllocateMemory(device_, &alloc, nullptr, &import.memory);
  if (rc != VK_SUCCESS) {
    close(own);
  } else {
    rc = f.BindBufferMemory(device_, import.buffer, import.memory, 0);
  }
  if (rc != VK_SUCCESS) {
    ihs::log::warn(
        "[VideoPlayer] dma-buf import failed ({}): {} bytes, the device wants "
        "{}; copying instead",
        static_cast<int>(rc), size, req.size);
    return false;
  }
  return true;
}

void VkFrameRing::DestroyImport(const Import& import) {
  if (import.buffer != VK_NULL_HANDLE) {
    fn_->DestroyBuffer(device_, import.buffer, nullptr);
  }
  if (import.memory != VK_NULL_HANDLE) {
    fn_->FreeMemory(device_, import.memory, nullptr);  // closes its descriptor
  }
}

bool VkFrameRing::CopyFrame(GstBuffer* buffer,
                            const GstVideoInfo& info,
                            Slot& slot,
                            Layout& layout) {
  const bool column = layout.kind == Kind::kColumn;
  dmabuf_import::ColumnLayout columns;
  std::array<size_t, 2> column_size{};
  if (column) {
    const GstVideoMeta* meta = gst_buffer_get_video_meta(buffer);
    columns = dmabuf_import::ColumnNv12Layout(
        GST_VIDEO_INFO_WIDTH(&info), GST_VIDEO_INFO_HEIGHT(&info),
        GST_VIDEO_TILE_Y_TILES(meta != nullptr
                                   ? meta->stride[0]
                                   : GST_VIDEO_INFO_PLANE_STRIDE(&info, 0)),
        true);
    for (size_t p = 0; p < 2; ++p) {
      column_size[p] = static_cast<size_t>(columns.columns_width) *
                       static_cast<size_t>(columns.rows[p]);
    }
  }
  if (!InitStaging(slot, layout.kind, column_size[0] + column_size[1])) {
    return false;
  }
  GstVideoFrame frame;
  if (!gst_video_frame_map(&frame, &info, buffer, GST_MAP_READ)) {
    ihs::log::error("[VideoPlayer] Cannot read video frame out from buffer");
    return false;
  }
  const uint32_t cw = (width_ + 1) / 2;
  const uint32_t ch = (height_ + 1) / 2;
  size_t at = 0;
  if (column) {
    // As they are: the shader reads columns.
    for (size_t p = 0; p < 2; ++p) {
      const auto* from =
          static_cast<const guint8*>(GST_VIDEO_FRAME_PLANE_DATA(&frame, p));
      const GstMapInfo& map = frame.map[frame.meta != nullptr ? p : 0];
      if (from < map.data ||
          map.size - static_cast<size_t>(from - map.data) < column_size[p]) {
        gst_video_frame_unmap(&frame);
        return false;
      }
      std::memcpy(slot.mapped + at, from, column_size[p]);
      layout.start[p] = static_cast<uint32_t>(at);
      at += column_size[p];
    }
    layout.y_stride = kColumnBytes * static_cast<uint32_t>(columns.rows[0]);
    layout.uv_stride = kColumnBytes * static_cast<uint32_t>(columns.rows[1]);
  }
  for (guint p = 0; !column && p < GST_VIDEO_FRAME_N_PLANES(&frame); ++p) {
    const uint32_t row = p == 0 ? width_ : cw * layout.uv_step;
    const uint32_t rows = p == 0 ? height_ : ch;
    const size_t to_stride = Aligned(row);
    const auto stride = GST_VIDEO_FRAME_PLANE_STRIDE(&frame, p);
    const auto* from =
        static_cast<const uint8_t*>(GST_VIDEO_FRAME_PLANE_DATA(&frame, p));
    layout.start[p] = static_cast<uint32_t>(at);
    if (static_cast<size_t>(stride) == to_stride && to_stride == row) {
      std::memcpy(slot.mapped + at, from, to_stride * rows);
    } else {
      for (uint32_t y = 0; y < rows; ++y) {
        std::memcpy(slot.mapped + at + y * to_stride,
                    from + static_cast<ptrdiff_t>(y) * stride, row);
      }
    }
    at += to_stride * rows;
  }
  gst_video_frame_unmap(&frame);
  if (layout.uv_step == 2) {
    layout.start[2] = layout.start[1];
  }
  if (!column) {
    layout.y_stride = Aligned(width_);
    layout.uv_stride = Aligned(cw * layout.uv_step);
  }
  if (!logged_copy_) {
    logged_copy_ = true;
    ihs::log::info("[VideoPlayer] Vulkan: copying {} frames to the GPU",
                   GST_VIDEO_INFO_NAME(&info));
  }
  return true;
}

bool VkFrameRing::Convert(Slot& slot,
                          const Source& source,
                          const Layout& layout,
                          const GstVideoColorimetry& color,
                          const dmabuf_import::Balance& balance,
                          GstBuffer* held) {
  // Made when the first frame needs it.  The hue one is asked for with the
  // first hue and used once compiled; until then the hue is left out.
  bool with_hue = false;
  VkPipeline pipeline =
      PipelineFor(layout.kind, balance.hue != 0.0f, &with_hue);
  if (pipeline == VK_NULL_HANDLE) {
    return false;
  }
  dmabuf_import::Balance applied = balance;
  if (!with_hue) {
    applied.hue = 0.0f;
  }
  auto& f = *fn_;
  const std::array<VkDescriptorBufferInfo, 2> planes{{
      {source.luma, 0, VK_WHOLE_SIZE},
      {source.chroma, 0, VK_WHOLE_SIZE},
  }};
  std::array<VkWriteDescriptorSet, 2> writes{};
  writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
  writes[0].dstSet = slot.set;
  writes[0].dstBinding = 0;
  writes[0].descriptorCount = 1;
  writes[0].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
  writes[0].pBufferInfo = &planes[0];
  writes[1] = writes[0];
  writes[1].dstBinding = 2;
  writes[1].pBufferInfo = &planes[1];
  f.UpdateDescriptorSets(device_, static_cast<uint32_t>(writes.size()),
                         writes.data(), 0, nullptr);

  std::array<float, 9> matrix{};
  std::array<float, 3> offset{};
  dmabuf_import::YuvToRgb(color, matrix, offset);
  dmabuf_import::ApplyBalance(applied, matrix, offset);
  Params params{};
  // For samples as bytes, with the offsets multiplied out.  The matrix is by
  // columns, and has U in red and V in blue only with a hue setting, which
  // the hue shader alone reads.
  for (size_t i = 0; i < 3; ++i) {
    params.base[i] = -(matrix[i] * offset[0] + matrix[3 + i] * offset[1] +
                       matrix[6 + i] * offset[2]);
  }
  params.y = matrix[0] / 255.0f;
  params.v_r = matrix[6] / 255.0f;
  params.u_g = matrix[4] / 255.0f;
  params.v_g = matrix[7] / 255.0f;
  params.u_b = matrix[5] / 255.0f;
  params.u_r = matrix[3] / 255.0f;
  params.v_b = matrix[8] / 255.0f;
  params.size = {width_, height_};
  params.y_start = layout.start[0] / kReadSize;
  params.y_stride = layout.y_stride / kReadSize;
  params.u_start = layout.start[1] / kReadSize;
  params.v_start = layout.start[2] / kReadSize;
  params.uv_stride = layout.uv_stride / kReadSize;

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

  // The decoder wrote its memory outside Vulkan: take it over, and give it
  // back after.  A copy needs neither; submitting makes host writes visible.
  std::array<VkBufferMemoryBarrier, 2> acquire{};
  acquire[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  acquire[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  acquire[0].srcQueueFamilyIndex = foreign_family_;
  acquire[0].dstQueueFamilyIndex = queue_family_;
  acquire[0].buffer = source.luma;
  acquire[0].size = VK_WHOLE_SIZE;
  acquire[1] = acquire[0];
  acquire[1].buffer = source.chroma;
  std::array<VkBufferMemoryBarrier, 2> release = acquire;
  for (VkBufferMemoryBarrier& barrier : release) {
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = 0;
    barrier.srcQueueFamilyIndex = queue_family_;
    barrier.dstQueueFamilyIndex = foreign_family_;
  }
  uint32_t buffers = 0;
  if (held != nullptr) {
    buffers = source.chroma != source.luma ? 2 : 1;
  }

  VkImageMemoryBarrier to_write{};
  to_write.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  // The whole image is overwritten, so its old contents can be discarded.
  // The engine has released it and its sampling work has retired.
  to_write.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
  to_write.newLayout = VK_IMAGE_LAYOUT_GENERAL;
  to_write.srcAccessMask = 0;
  to_write.dstAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  to_write.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_write.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  to_write.image = slot.image;
  to_write.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  f.CmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                       buffers, acquire.data(), 1, &to_write);

  f.CmdBindPipeline(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  f.CmdBindDescriptorSets(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          pipeline_layout_, 0, 1, &slot.set, 0, nullptr);
  f.CmdPushConstants(slot.cmd, pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                     sizeof(params), &params);
  // Each invocation converts 16x2 pixels.
  const uint32_t across = 16 * group_.x;
  const uint32_t down = 2 * group_.y;
  f.CmdDispatch(slot.cmd, (width_ + across - 1) / across,
                (height_ + down - 1) / down, 1);

  VkImageMemoryBarrier to_read = to_write;
  to_read.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
  to_read.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  to_read.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
  to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  f.CmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, nullptr,
                       buffers, release.data(), 1, &to_read);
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
  // The engine samples with no further synchronization, so the image must be
  // complete before the frame is marked available.
  const bool done = f.WaitForFences(device_, 1, &slot.fence, VK_TRUE,
                                    kConvertTimeoutNs) == VK_SUCCESS;
  if (!done) {
    // FreeSlot will not hand this slot out until its fence signals, and
    // teardown waits for it.  Until then the decoder must not reuse the frame.
    ihs::log::error("[VideoPlayer] Vulkan conversion did not complete");
    std::scoped_lock lock(mutex_);
    slot.in_flight = true;
    slot.held = held != nullptr ? gst_buffer_ref(held) : nullptr;
  }
  return done;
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
