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

#include "vk_preview.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

#include <ihs/platform_view.h>

#include "logging/logging.h"
#include "nv12.h"

namespace camera_plugin {

namespace {

// How long a conversion may take before the picture is given up on.  It is
// one small dispatch; this only bounds a wedged queue.
constexpr uint64_t kConvertTimeoutNs = 200'000'000;
// How long teardown waits for a conversion that timed out.
constexpr uint64_t kTeardownWaitNs = 1'000'000'000;
// The camera's dma-bufs kept imported: a stream has a few.
constexpr size_t kMaxImports = 16;
// Imports in a row that fail before none is tried.
constexpr int kMaxImportFailures = 10;

constexpr uint32_t kYuy2Shader[] =
#include "shaders/yuy2_to_rgba.inc"
    ;
constexpr uint32_t kNv12Shader[] =
#include "shaders/nv12_to_rgba.inc"
    ;
constexpr uint32_t kRgbShader[] =
#include "shaders/rgb_to_rgba.inc"
    ;

// The shader's push constants.
struct Params {
  std::array<uint32_t, 2> size;
  uint32_t stride;
  uint32_t start;
  uint32_t chroma;
  uint32_t chroma_stride;
};

// Each invocation converts 8 pixels of a row.
constexpr uint32_t kPixelsPerInvocation = 8;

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
    if ((type_bits & (1U << i)) != 0 &&
        (props.memoryTypes[i].propertyFlags & want) == want) {
      return static_cast<int32_t>(i);
    }
  }
  return -1;
}

}  // namespace

// Entry points, loaded through the shell's (interposed) vkGetInstanceProcAddr
// rather than a shared dispatcher, which a Vulkan backend defines and a plugin
// defining it too would collide with in builds without one.
struct VkPreview::Fn {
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

std::unique_ptr<VkPreview> VkPreview::Create(const CameraFormat format,
                                             const uint32_t width,
                                             const uint32_t height) {
  if (width == 0 || height == 0) {
    return nullptr;
  }
  std::unique_ptr<VkPreview> preview(new VkPreview(format, width, height));
  if (!preview->Init()) {
    return nullptr;
  }
  return preview;
}

VkPreview::VkPreview(const CameraFormat format,
                     const uint32_t width,
                     const uint32_t height)
    : format_(format),
      width_(width),
      height_(height),
      fn_(std::make_unique<Fn>()) {}

size_t VkPreview::PictureBytes() const {
  const auto w = static_cast<size_t>(width_);
  const auto h = static_cast<size_t>(height_);
  switch (format_) {
    case CameraFormat::kYuy2:
      return w * h * 2;
    case CameraFormat::kNv12:
      return Nv12Bytes(static_cast<int>(width_), static_cast<int>(height_));
    case CameraFormat::kMjpeg:
      return w * h * 3;
  }
  return 0;
}

// 16x16 where the device allows it, else 8x8; CAMERA_VK_GROUP=32x8 and the
// like to measure others.  At 1280x720 on a Raspberry Pi 4 (V3D 4.2, Mesa
// 26.2), the share of its compute engine for YUY2: 16x16 18%, 32x8 18%, 8x32
// 18%, 16x8 21%, 8x16 21%, 32x4 21%, 8x8 34%, 16x4 33%.  NV12 the same within
// 1%.  On a desktop GPU any of them takes well under a millisecond.
void VkPreview::ChooseGroup(const VkPhysicalDeviceLimits& limits) {
  const auto fits = [&](const uint32_t x, const uint32_t y) {
    return x <= limits.maxComputeWorkGroupSize[0] &&
           y <= limits.maxComputeWorkGroupSize[1] &&
           x * y <= limits.maxComputeWorkGroupInvocations;
  };
  if (fits(16, 16)) {
    group_x_ = 16;
    group_y_ = 16;
  }
  if (const char* env = std::getenv("CAMERA_VK_GROUP")) {
    // Two decimal numbers with an 'x' between them and nothing else.
    const auto number = [](const std::string_view digits) -> uint32_t {
      uint32_t value = 0;
      const char* const end = digits.data() + digits.size();
      const auto [stop, error] = std::from_chars(digits.data(), end, value);
      return error == std::errc() && stop == end && value <= 1024 ? value : 0;
    };
    const std::string_view text(env);
    const auto split = text.find('x');
    const uint32_t x =
        split == std::string_view::npos ? 0 : number(text.substr(0, split));
    const uint32_t y =
        split == std::string_view::npos ? 0 : number(text.substr(split + 1));
    if (x > 0 && y > 0 && fits(x, y)) {
      group_x_ = x;
      group_y_ = y;
    } else {
      ihs::log::warn("[VkPreview] CAMERA_VK_GROUP={} does not fit; {}x{}", env,
                     group_x_, group_y_);
    }
  }
}

bool VkPreview::Init() {
  IhsVulkanContext ctx{};
  ctx.struct_size = sizeof(ctx);
  if (ihs_pv_vulkan_context(&ctx) != IHS_PV_OK || ctx.device == nullptr ||
      ctx.get_instance_proc_addr == nullptr) {
    return false;  // not a Vulkan backend: the GL preview applies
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
    ihs::log::error("[VkPreview] vkGetDeviceProcAddr unavailable");
    device_ = VK_NULL_HANDLE;
    return false;
  }
  bool ok = true;
  const auto device_fn = [&](const char* name) {
    auto p = gdpa(device_, name);
    ok = ok && p != nullptr;
    return p;
  };
  auto& f = *fn_;
  f.GetPhysicalDeviceMemoryProperties =
      reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(
          gipa(instance, "vkGetPhysicalDeviceMemoryProperties"));
  ok = f.GetPhysicalDeviceMemoryProperties != nullptr;
  if (const auto properties =
          reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
              gipa(instance, "vkGetPhysicalDeviceProperties"))) {
    VkPhysicalDeviceProperties props{};
    properties(physical_device_, &props);
    ChooseGroup(props.limits);
  }
#define CAMERA_VK_DEVICE_FN(name) \
  f.name = reinterpret_cast<PFN_vk##name>(device_fn("vk" #name))
  CAMERA_VK_DEVICE_FN(CreateImage);
  CAMERA_VK_DEVICE_FN(DestroyImage);
  CAMERA_VK_DEVICE_FN(GetImageMemoryRequirements);
  CAMERA_VK_DEVICE_FN(BindImageMemory);
  CAMERA_VK_DEVICE_FN(CreateBuffer);
  CAMERA_VK_DEVICE_FN(DestroyBuffer);
  CAMERA_VK_DEVICE_FN(GetBufferMemoryRequirements);
  CAMERA_VK_DEVICE_FN(BindBufferMemory);
  CAMERA_VK_DEVICE_FN(AllocateMemory);
  CAMERA_VK_DEVICE_FN(FreeMemory);
  CAMERA_VK_DEVICE_FN(MapMemory);
  CAMERA_VK_DEVICE_FN(CreateCommandPool);
  CAMERA_VK_DEVICE_FN(DestroyCommandPool);
  CAMERA_VK_DEVICE_FN(AllocateCommandBuffers);
  CAMERA_VK_DEVICE_FN(ResetCommandBuffer);
  CAMERA_VK_DEVICE_FN(BeginCommandBuffer);
  CAMERA_VK_DEVICE_FN(EndCommandBuffer);
  CAMERA_VK_DEVICE_FN(CmdPipelineBarrier);
  CAMERA_VK_DEVICE_FN(CreateImageView);
  CAMERA_VK_DEVICE_FN(DestroyImageView);
  CAMERA_VK_DEVICE_FN(CreateDescriptorSetLayout);
  CAMERA_VK_DEVICE_FN(DestroyDescriptorSetLayout);
  CAMERA_VK_DEVICE_FN(CreateDescriptorPool);
  CAMERA_VK_DEVICE_FN(DestroyDescriptorPool);
  CAMERA_VK_DEVICE_FN(AllocateDescriptorSets);
  CAMERA_VK_DEVICE_FN(UpdateDescriptorSets);
  CAMERA_VK_DEVICE_FN(CreateShaderModule);
  CAMERA_VK_DEVICE_FN(DestroyShaderModule);
  CAMERA_VK_DEVICE_FN(CreatePipelineLayout);
  CAMERA_VK_DEVICE_FN(DestroyPipelineLayout);
  CAMERA_VK_DEVICE_FN(CreateComputePipelines);
  CAMERA_VK_DEVICE_FN(DestroyPipeline);
  CAMERA_VK_DEVICE_FN(CmdBindPipeline);
  CAMERA_VK_DEVICE_FN(CmdBindDescriptorSets);
  CAMERA_VK_DEVICE_FN(CmdPushConstants);
  CAMERA_VK_DEVICE_FN(CmdDispatch);
  CAMERA_VK_DEVICE_FN(CreateFence);
  CAMERA_VK_DEVICE_FN(DestroyFence);
  CAMERA_VK_DEVICE_FN(ResetFences);
  CAMERA_VK_DEVICE_FN(WaitForFences);
  CAMERA_VK_DEVICE_FN(GetFenceStatus);
  CAMERA_VK_DEVICE_FN(QueueSubmit);
#undef CAMERA_VK_DEVICE_FN
  if (!ok) {
    ihs::log::error("[VkPreview] a Vulkan entry point is missing");
    device_ = VK_NULL_HANDLE;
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
    ihs::log::error("[VkPreview] the Vulkan queue runs no compute shaders");
    return false;
  }

  VkCommandPoolCreateInfo pool_info{};
  pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  pool_info.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
  pool_info.queueFamilyIndex = queue_family_;
  if (f.CreateCommandPool(device_, &pool_info, nullptr, &pool_) != VK_SUCCESS) {
    ihs::log::error("[VkPreview] vkCreateCommandPool failed");
    return false;
  }
  if (!InitPipeline()) {
    return false;  // the destructor frees what was made
  }
  for (auto& slot : slots_) {
    if (!InitSlot(slot)) {
      return false;
    }
  }
  can_import_ = format_ != CameraFormat::kMjpeg && InitImport(ctx);
  ihs::log::info(
      "[VkPreview] Vulkan textures: {}x{} RGBA from {}, {} images, converted "
      "on the GPU in {}x{} groups; dma-buf import {}",
      width_, height_, CameraFormatName(format_), kSlots, group_x_, group_y_,
      can_import_ ? "on" : "off");
  return true;
}

bool VkPreview::InitImport(const IhsVulkanContext& ctx) {
  const char* env = std::getenv("CAMERA_DMABUF");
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

bool VkPreview::InitPipeline() {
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
  bindings[2].binding = 2;  // NV12's UV plane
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
    ihs::log::error("[VkPreview] descriptor setup failed");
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
    ihs::log::error("[VkPreview] vkCreatePipelineLayout failed");
    return false;
  }

  VkShaderModuleCreateInfo module_info{};
  module_info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
  const auto use = [&module_info](const auto& code) {
    module_info.codeSize = sizeof(code);
    module_info.pCode = code;
  };
  switch (format_) {
    case CameraFormat::kYuy2:
      use(kYuy2Shader);
      break;
    case CameraFormat::kNv12:
      use(kNv12Shader);
      break;
    case CameraFormat::kMjpeg:
      use(kRgbShader);
      break;
  }
  VkShaderModule shader = VK_NULL_HANDLE;
  if (f.CreateShaderModule(device_, &module_info, nullptr, &shader) !=
      VK_SUCCESS) {
    ihs::log::error("[VkPreview] vkCreateShaderModule failed");
    return false;
  }
  // The shader's local_size_x_id and local_size_y_id.
  const std::array<VkSpecializationMapEntry, 2> entries{{
      {0, 0, sizeof(uint32_t)},
      {1, sizeof(uint32_t), sizeof(uint32_t)},
  }};
  const std::array<uint32_t, 2> group{group_x_, group_y_};
  VkSpecializationInfo specialization{};
  specialization.mapEntryCount = static_cast<uint32_t>(entries.size());
  specialization.pMapEntries = entries.data();
  specialization.dataSize = sizeof(group);
  specialization.pData = group.data();
  VkComputePipelineCreateInfo info{};
  info.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
  info.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
  info.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
  info.stage.module = shader;
  info.stage.pName = "main";
  info.stage.pSpecializationInfo = &specialization;
  info.layout = pipeline_layout_;
  const VkResult result = f.CreateComputePipelines(device_, VK_NULL_HANDLE, 1,
                                                   &info, nullptr, &pipeline_);
  f.DestroyShaderModule(device_, shader, nullptr);
  if (result != VK_SUCCESS) {
    ihs::log::error("[VkPreview] vkCreateComputePipelines failed");
    pipeline_ = VK_NULL_HANDLE;
    return false;
  }
  return true;
}

bool VkPreview::InitSlot(Slot& slot) {
  auto& f = *fn_;
  slot.preview = this;
  VkDescriptorSetAllocateInfo set_info{};
  set_info.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
  set_info.descriptorPool = set_pool_;
  set_info.descriptorSetCount = 1;
  set_info.pSetLayouts = &set_layout_;
  VkCommandBufferAllocateInfo cmd_info{};
  cmd_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cmd_info.commandPool = pool_;
  cmd_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
  cmd_info.commandBufferCount = 1;
  VkFenceCreateInfo fence_info{};
  fence_info.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
  if (f.AllocateDescriptorSets(device_, &set_info, &slot.set) != VK_SUCCESS ||
      f.AllocateCommandBuffers(device_, &cmd_info, &slot.cmd) != VK_SUCCESS ||
      f.CreateFence(device_, &fence_info, nullptr, &slot.fence) != VK_SUCCESS) {
    ihs::log::error("[VkPreview] slot setup failed");
    return false;
  }

  VkPhysicalDeviceMemoryProperties props{};
  f.GetPhysicalDeviceMemoryProperties(physical_device_, &props);

  // The image the engine samples.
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
    ihs::log::error("[VkPreview] vkCreateImage failed");
    return false;
  }
  VkMemoryRequirements image_req{};
  f.GetImageMemoryRequirements(device_, slot.image, &image_req);
  const int32_t image_type = FindMemoryType(
      props, image_req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
  VkMemoryAllocateInfo image_alloc{};
  image_alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  image_alloc.allocationSize = image_req.size;
  image_alloc.memoryTypeIndex = static_cast<uint32_t>(image_type);
  if (image_type < 0 ||
      f.AllocateMemory(device_, &image_alloc, nullptr, &slot.image_memory) !=
          VK_SUCCESS ||
      f.BindImageMemory(device_, slot.image, slot.image_memory, 0) !=
          VK_SUCCESS) {
    ihs::log::error("[VkPreview] texture memory allocation failed");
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
    ihs::log::error("[VkPreview] vkCreateImageView failed");
    return false;
  }

  // The buffer each picture is copied to, mapped for as long as it lives.
  // Rounded up to whole words, which the shader reads.
  VkBufferCreateInfo buffer_info{};
  buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_info.size = (PictureBytes() + 3) & ~VkDeviceSize{3};
  buffer_info.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
  buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (f.CreateBuffer(device_, &buffer_info, nullptr, &slot.staging) !=
      VK_SUCCESS) {
    ihs::log::error("[VkPreview] vkCreateBuffer failed");
    return false;
  }
  VkMemoryRequirements buffer_req{};
  f.GetBufferMemoryRequirements(device_, slot.staging, &buffer_req);
  const int32_t buffer_type =
      FindMemoryType(props, buffer_req.memoryTypeBits,
                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
  VkMemoryAllocateInfo buffer_alloc{};
  buffer_alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  buffer_alloc.allocationSize = buffer_req.size;
  buffer_alloc.memoryTypeIndex = static_cast<uint32_t>(buffer_type);
  void* mapped = nullptr;
  if (buffer_type < 0 ||
      f.AllocateMemory(device_, &buffer_alloc, nullptr, &slot.staging_memory) !=
          VK_SUCCESS ||
      f.BindBufferMemory(device_, slot.staging, slot.staging_memory, 0) !=
          VK_SUCCESS ||
      f.MapMemory(device_, slot.staging_memory, 0, VK_WHOLE_SIZE, 0, &mapped) !=
          VK_SUCCESS) {
    ihs::log::error("[VkPreview] upload buffer allocation failed");
    return false;
  }
  slot.mapped = static_cast<uint8_t*>(mapped);

  // The image; the buffers are set for each picture (Convert).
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
  slot.descriptor.release_callback = &VkPreview::Release;
  slot.descriptor.release_context = &slot;
  return true;
}

VkPreview::~VkPreview() {
  if (device_ == VK_NULL_HANDLE) {
    return;
  }
  auto& f = *fn_;
  // The engine released every image before the texture's unregistration
  // completed, which is what destroys this.  A conversion whose wait timed
  // out may still be running: give it a bounded wait, and if it has not
  // finished, leave everything allocated rather than free memory the GPU may
  // still use.
  for (auto& slot : slots_) {
    if (slot.in_flight && f.WaitForFences(device_, 1, &slot.fence, VK_TRUE,
                                          kTeardownWaitNs) != VK_SUCCESS) {
      ihs::log::error(
          "[VkPreview] a conversion is still running at teardown; its "
          "objects are left allocated");
      return;
    }
  }
  for (const Import& import : imports_) {
    DestroyImport(import);
  }
  for (auto& slot : slots_) {
    if (slot.fence != VK_NULL_HANDLE) {
      f.DestroyFence(device_, slot.fence, nullptr);
    }
    if (slot.view != VK_NULL_HANDLE) {
      f.DestroyImageView(device_, slot.view, nullptr);
    }
    if (slot.image != VK_NULL_HANDLE) {
      f.DestroyImage(device_, slot.image, nullptr);
    }
    if (slot.image_memory != VK_NULL_HANDLE) {
      f.FreeMemory(device_, slot.image_memory, nullptr);
    }
    if (slot.staging != VK_NULL_HANDLE) {
      f.DestroyBuffer(device_, slot.staging, nullptr);
    }
    if (slot.staging_memory != VK_NULL_HANDLE) {
      f.FreeMemory(device_, slot.staging_memory, nullptr);  // unmaps too
    }
  }
  if (pipeline_ != VK_NULL_HANDLE) {
    f.DestroyPipeline(device_, pipeline_, nullptr);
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

int VkPreview::FreeSlot() {
  std::scoped_lock lock(mutex_);
  int free = -1;
  for (int i = 0; i < static_cast<int>(kSlots); ++i) {
    Slot& slot = slots_[static_cast<size_t>(i)];
    // A conversion that timed out is over once its fence has signaled.
    if (slot.in_flight &&
        fn_->GetFenceStatus(device_, slot.fence) == VK_SUCCESS) {
      slot.in_flight = false;
    }
    if (free < 0 && i != current_ && slot.engine_refs == 0 && !slot.in_flight) {
      free = i;
    }
  }
  return free;
}

VkPreview::Drawn VkPreview::Draw(const uint8_t* picture) {
  const int index = FreeSlot();
  if (index < 0) {
    return Drawn::kDropped;  // every other image is held or being written
  }
  Slot& slot = slots_[static_cast<size_t>(index)];
  std::memcpy(slot.mapped, picture, PictureBytes());
  // Rows without padding; NV12's UV rows after the Y rows.
  uint32_t stride = width_ * 3;
  uint32_t chroma_start = 0;
  uint32_t chroma_stride = 0;
  if (format_ == CameraFormat::kYuy2) {
    stride = width_ * 2;
  } else if (format_ == CameraFormat::kNv12) {
    stride = width_;
    chroma_start = width_ * height_;
    chroma_stride = (width_ + 1) / 2 * 2;
  }
  if (!Convert(slot, slot.staging, slot.staging, 0, stride, chroma_start,
               chroma_stride, false)) {
    return Drawn::kFailed;
  }
  std::scoped_lock lock(mutex_);
  current_ = index;
  return Drawn::kYes;
}

VkPreview::Drawn VkPreview::DrawDmaBuf(const DmaPicture& picture) {
  if (!can_import_ || format_ == CameraFormat::kMjpeg) {
    return Drawn::kNotImported;
  }
  const bool nv12 = format_ == CameraFormat::kNv12;
  // How far in each buffer the shader reads.
  const VkDeviceSize rows = VkDeviceSize{height_ - 1} * picture.stride;
  const VkDeviceSize end =
      picture.offset + rows + (nv12 ? width_ : VkDeviceSize{width_} * 2);
  VkDeviceSize chroma_end = 0;
  if (nv12) {
    chroma_end = picture.chroma_offset +
                 VkDeviceSize{(height_ + 1) / 2 - 1} * picture.chroma_stride +
                 (width_ + 1) / 2 * 2;
  }
  const bool apart = nv12 && picture.chroma_fd != picture.fd;
  VkBuffer source =
      ImportFd(picture.fd, apart ? end : std::max(end, chroma_end));
  VkBuffer chroma = apart ? ImportFd(picture.chroma_fd, chroma_end) : source;
  if (source == VK_NULL_HANDLE || chroma == VK_NULL_HANDLE) {
    return Drawn::kNotImported;
  }
  const int index = FreeSlot();
  if (index < 0) {
    return Drawn::kDropped;
  }
  Slot& slot = slots_[static_cast<size_t>(index)];
  if (!Convert(slot, source, chroma, picture.offset, picture.stride,
               picture.chroma_offset, picture.chroma_stride, true)) {
    return Drawn::kFailed;
  }
  std::scoped_lock lock(mutex_);
  current_ = index;
  return Drawn::kYes;
}

VkBuffer VkPreview::ImportFd(const int fd, const VkDeviceSize end) {
  struct stat st {};
  const off_t held = lseek(fd, 0, SEEK_END);
  if (held <= 0 || fstat(fd, &st) != 0) {
    return VK_NULL_HANDLE;
  }
  // The shader reads whole words, and nothing may reach past the end.
  const VkDeviceSize size = static_cast<VkDeviceSize>(held) & ~VkDeviceSize{3};
  if ((end + 3) / 4 * 4 > size || size > UINT32_MAX) {
    return VK_NULL_HANDLE;
  }
  for (Import& import : imports_) {
    if (import.dev == static_cast<uint64_t>(st.st_dev) &&
        import.ino == static_cast<uint64_t>(st.st_ino) && import.size == size) {
      import.last_used = ++tick_;
      return import.buffer;
    }
  }
  const bool idle = std::none_of(slots_.begin(), slots_.end(),
                                 [](const Slot& s) { return s.in_flight; });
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
  if (!CreateImport(fd, size, import)) {
    DestroyImport(import);
    if (++import_failures_ >= kMaxImportFailures) {
      ihs::log::warn("[VkPreview] dma-buf import turned off: copying");
      can_import_ = false;
    }
    return VK_NULL_HANDLE;
  }
  import_failures_ = 0;
  import.dev = static_cast<uint64_t>(st.st_dev);
  import.ino = static_cast<uint64_t>(st.st_ino);
  import.size = size;
  import.last_used = ++tick_;
  imports_.push_back(import);
  return import.buffer;
}

bool VkPreview::CreateImport(const int fd,
                             const VkDeviceSize size,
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
    ihs::log::warn("[VkPreview] dma-buf import failed ({}); copying instead",
                   static_cast<int>(rc));
    return false;
  }
  VkMemoryRequirements req{};
  f.GetBufferMemoryRequirements(device_, import.buffer, &req);
  VkPhysicalDeviceMemoryProperties props{};
  f.GetPhysicalDeviceMemoryProperties(physical_device_, &props);
  const int32_t type =
      FindMemoryType(props, req.memoryTypeBits & fd_props.memoryTypeBits, 0);
  // On success the device owns the descriptor it is given.
  const int own = type < 0 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (own < 0) {
    ihs::log::warn("[VkPreview] dma-buf import: no memory type; copying");
    return false;
  }
  // The dedicated allocation first in the chain, as video_player_linux has
  // it: some drivers see it only there.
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
        "[VkPreview] dma-buf import failed ({}): {} bytes, the device wants "
        "{}; copying instead",
        static_cast<int>(rc), size, req.size);
    return false;
  }
  return true;
}

void VkPreview::DestroyImport(const Import& import) const {
  if (import.buffer != VK_NULL_HANDLE) {
    fn_->DestroyBuffer(device_, import.buffer, nullptr);
  }
  if (import.memory != VK_NULL_HANDLE) {
    fn_->FreeMemory(device_, import.memory, nullptr);  // closes its descriptor
  }
}

void VkPreview::ForgetImports() {
  // A conversion that timed out may still read one: then they stay, until
  // the next time or teardown.
  if (std::any_of(slots_.begin(), slots_.end(),
                  [](const Slot& s) { return s.in_flight; })) {
    return;
  }
  for (const Import& import : imports_) {
    DestroyImport(import);
  }
  imports_.clear();
}

bool VkPreview::Convert(Slot& slot,
                        VkBuffer source,
                        VkBuffer chroma,
                        const uint32_t start,
                        const uint32_t stride,
                        const uint32_t chroma_start,
                        const uint32_t chroma_stride,
                        const bool imported) {
  auto& f = *fn_;
  const std::array<VkDescriptorBufferInfo, 2> planes{{
      {source, 0, VK_WHOLE_SIZE},
      {chroma, 0, VK_WHOLE_SIZE},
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
  Params params{};
  params.size = {width_, height_};
  params.stride = stride;
  params.start = start;
  params.chroma = chroma_start;
  params.chroma_stride = chroma_stride;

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
  // The camera wrote its buffers outside Vulkan: take them over, and give
  // them back after.  A copy needs neither; submitting makes host writes
  // visible.
  std::array<VkBufferMemoryBarrier, 2> acquire{};
  acquire[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
  acquire[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
  acquire[0].srcQueueFamilyIndex = foreign_family_;
  acquire[0].dstQueueFamilyIndex = queue_family_;
  acquire[0].buffer = source;
  acquire[0].size = VK_WHOLE_SIZE;
  acquire[1] = acquire[0];
  acquire[1].buffer = chroma;
  std::array<VkBufferMemoryBarrier, 2> release = acquire;
  for (VkBufferMemoryBarrier& barrier : release) {
    barrier.srcAccessMask = 0;
    barrier.dstAccessMask = 0;
    barrier.srcQueueFamilyIndex = queue_family_;
    barrier.dstQueueFamilyIndex = foreign_family_;
  }
  uint32_t buffers = 0;
  if (imported) {
    buffers = chroma != source ? 2 : 1;
  }
  f.CmdPipelineBarrier(slot.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                       VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, nullptr,
                       buffers, acquire.data(), 1, &to_write);
  f.CmdBindPipeline(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_);
  f.CmdBindDescriptorSets(slot.cmd, VK_PIPELINE_BIND_POINT_COMPUTE,
                          pipeline_layout_, 0, 1, &slot.set, 0, nullptr);
  f.CmdPushConstants(slot.cmd, pipeline_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0,
                     sizeof(params), &params);
  const uint32_t columns =
      (width_ + kPixelsPerInvocation - 1) / kPixelsPerInvocation;
  f.CmdDispatch(slot.cmd, (columns + group_x_ - 1) / group_x_,
                (height_ + group_y_ - 1) / group_y_, 1);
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
  // Submitting makes the copy's host writes visible.
  if (f.QueueSubmit(queue_, 1, &submit, slot.fence) != VK_SUCCESS) {
    ihs::log::error("[VkPreview] vkQueueSubmit failed");
    return false;
  }
  // The engine samples with no further synchronization, so the image must be
  // complete before the frame is marked available.
  const bool done = f.WaitForFences(device_, 1, &slot.fence, VK_TRUE,
                                    kConvertTimeoutNs) == VK_SUCCESS;
  if (!done) {
    // FreeSlot will not hand this slot out until its fence signals, and
    // teardown waits for it.
    ihs::log::error("[VkPreview] a conversion did not complete");
    std::scoped_lock lock(mutex_);
    slot.in_flight = true;
  }
  return done;
}

const FlutterDesktopGpuSurfaceDescriptor* VkPreview::Acquire() {
  std::scoped_lock lock(mutex_);
  if (current_ < 0) {
    return nullptr;
  }
  Slot& slot = slots_[static_cast<size_t>(current_)];
  ++slot.engine_refs;
  if (!taken_) {
    taken_ = true;
    ihs::log::info("[VkPreview] the engine took its first image");
  }
  return &slot.descriptor;
}

void VkPreview::Release(void* release_context) {
  auto* slot = static_cast<Slot*>(release_context);
  std::scoped_lock lock(slot->preview->mutex_);
  if (slot->engine_refs > 0) {
    --slot->engine_refs;
  }
}

}  // namespace camera_plugin
