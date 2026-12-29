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
// Converts pictures with VkPreview on whatever Vulkan device the machine has,
// and compares the pixels with PictureToRgb, the same conversion on the CPU.
// Skipped without a device.  The device setup and the read back are
// video_player_linux's (test/vulkan/vk_frame_ring_test.cc).

#include "vk_preview.h"

#include <dlfcn.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <ihs/platform_view.h>

#include "picture_rgb.h"

namespace {

using ::CameraFormat;
using camera_plugin::VkPreview;

struct Device {
  PFN_vkGetInstanceProcAddr gipa{};
  VkInstance instance{};
  VkPhysicalDevice physical{};
  VkDevice device{};
  VkQueue queue{};
  uint32_t family{0};
  std::vector<const char*> extensions;
} g_device;

template <typename Fn>
Fn Load(const char* name) {
  return reinterpret_cast<Fn>(g_device.gipa(g_device.instance, name));
}

// The ring's images are only sampled, so make them readable here.
VKAPI_ATTR VkResult VKAPI_CALL
CreateReadableImage(VkDevice device,
                    const VkImageCreateInfo* info,
                    const VkAllocationCallbacks* allocator,
                    VkImage* image) {
  VkImageCreateInfo readable = *info;
  readable.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
  return Load<PFN_vkCreateImage>("vkCreateImage")(device, &readable, allocator,
                                                  image);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL DeviceProc(VkDevice device,
                                                    const char* name) {
  if (std::strcmp(name, "vkCreateImage") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(&CreateReadableImage);
  }
  return Load<PFN_vkGetDeviceProcAddr>("vkGetDeviceProcAddr")(device, name);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL InstanceProc(VkInstance instance,
                                                      const char* name) {
  if (std::strcmp(name, "vkGetDeviceProcAddr") == 0) {
    return reinterpret_cast<PFN_vkVoidFunction>(&DeviceProc);
  }
  return g_device.gipa(instance, name);
}

bool MakeDevice() {
  void* lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
  if (lib == nullptr) {
    return false;
  }
  g_device.gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
      dlsym(lib, "vkGetInstanceProcAddr"));
  VkApplicationInfo app{};
  app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  app.apiVersion = VK_API_VERSION_1_1;
  VkInstanceCreateInfo instance_info{};
  instance_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  instance_info.pApplicationInfo = &app;
  if (Load<PFN_vkCreateInstance>("vkCreateInstance")(
          &instance_info, nullptr, &g_device.instance) != VK_SUCCESS) {
    return false;
  }
  uint32_t count = 1;
  Load<PFN_vkEnumeratePhysicalDevices>("vkEnumeratePhysicalDevices")(
      g_device.instance, &count, &g_device.physical);
  if (count == 0) {
    return false;
  }
  uint32_t families = 0;
  const auto get_families = Load<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
      "vkGetPhysicalDeviceQueueFamilyProperties");
  get_families(g_device.physical, &families, nullptr);
  std::vector<VkQueueFamilyProperties> properties(families);
  get_families(g_device.physical, &families, properties.data());
  constexpr VkQueueFlags kBoth = VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT;
  while (g_device.family < families &&
         (properties[g_device.family].queueFlags & kBoth) != kBoth) {
    ++g_device.family;
  }
  if (g_device.family == families) {
    return false;
  }
  const float priority = 1.0f;
  VkDeviceQueueCreateInfo queue_info{};
  queue_info.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
  queue_info.queueFamilyIndex = g_device.family;
  queue_info.queueCount = 1;
  queue_info.pQueuePriorities = &priority;
  VkDeviceCreateInfo device_info{};
  device_info.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
  device_info.queueCreateInfoCount = 1;
  device_info.pQueueCreateInfos = &queue_info;
  device_info.enabledExtensionCount =
      static_cast<uint32_t>(g_device.extensions.size());
  device_info.ppEnabledExtensionNames = g_device.extensions.data();
  if (Load<PFN_vkCreateDevice>("vkCreateDevice")(
          g_device.physical, &device_info, nullptr, &g_device.device) !=
      VK_SUCCESS) {
    return false;
  }
  Load<PFN_vkGetDeviceQueue>("vkGetDeviceQueue")(
      g_device.device, g_device.family, 0, &g_device.queue);
  return true;
}

}  // namespace

// The shell's, for the ring.
extern "C" int ihs_pv_vulkan_context(IhsVulkanContext* out) {
  out->instance = g_device.instance;
  out->physical_device = g_device.physical;
  out->device = g_device.device;
  out->queue = g_device.queue;
  out->queue_family_index = g_device.family;
  out->api_version = VK_API_VERSION_1_1;
  out->get_instance_proc_addr = reinterpret_cast<void*>(&InstanceProc);
  out->device_extensions = g_device.extensions.data();
  out->device_extension_count = g_device.extensions.size();
  return g_device.device != nullptr ? IHS_PV_OK : IHS_PV_ERR_UNSUPPORTED;
}

namespace {

constexpr VkDeviceSize kReadSize = VkDeviceSize{512} * 512 * 4;

// The pixels of the ring's newest image.
std::vector<uint8_t> Read(VkPreview& ring) {
  const auto* descriptor = ring.Acquire();
  if (descriptor == nullptr) {
    return {};
  }
  const auto* vk =
      static_cast<const FlutterDesktopVulkanImage*>(descriptor->handle);
  const auto image = reinterpret_cast<VkImage>(vk->image);
  VkDevice device = g_device.device;
  VkBufferCreateInfo buffer_info{};
  buffer_info.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
  buffer_info.size = kReadSize;
  buffer_info.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
  VkBuffer buffer{};
  Load<PFN_vkCreateBuffer>("vkCreateBuffer")(device, &buffer_info, nullptr,
                                             &buffer);
  VkMemoryRequirements req{};
  Load<PFN_vkGetBufferMemoryRequirements>("vkGetBufferMemoryRequirements")(
      device, buffer, &req);
  VkPhysicalDeviceMemoryProperties props{};
  Load<PFN_vkGetPhysicalDeviceMemoryProperties>(
      "vkGetPhysicalDeviceMemoryProperties")(g_device.physical, &props);
  constexpr VkMemoryPropertyFlags kHost = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                          VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  VkMemoryAllocateInfo alloc{};
  alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
  alloc.allocationSize = req.size;
  while ((req.memoryTypeBits & (1U << alloc.memoryTypeIndex)) == 0 ||
         (props.memoryTypes[alloc.memoryTypeIndex].propertyFlags & kHost) !=
             kHost) {
    ++alloc.memoryTypeIndex;
  }
  VkDeviceMemory memory{};
  Load<PFN_vkAllocateMemory>("vkAllocateMemory")(device, &alloc, nullptr,
                                                 &memory);
  Load<PFN_vkBindBufferMemory>("vkBindBufferMemory")(device, buffer, memory, 0);

  VkCommandPoolCreateInfo pool_info{};
  pool_info.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
  pool_info.queueFamilyIndex = g_device.family;
  VkCommandPool pool{};
  Load<PFN_vkCreateCommandPool>("vkCreateCommandPool")(device, &pool_info,
                                                       nullptr, &pool);
  VkCommandBufferAllocateInfo cmd_info{};
  cmd_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
  cmd_info.commandPool = pool;
  cmd_info.commandBufferCount = 1;
  VkCommandBuffer cmd{};
  Load<PFN_vkAllocateCommandBuffers>("vkAllocateCommandBuffers")(
      device, &cmd_info, &cmd);
  VkCommandBufferBeginInfo begin{};
  begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
  Load<PFN_vkBeginCommandBuffer>("vkBeginCommandBuffer")(cmd, &begin);
  VkImageMemoryBarrier barrier{};
  barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
  barrier.oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  barrier.image = image;
  barrier.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
  Load<PFN_vkCmdPipelineBarrier>("vkCmdPipelineBarrier")(
      cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
      0, 0, nullptr, 0, nullptr, 1, &barrier);
  VkBufferImageCopy region{};
  region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
  region.imageExtent = {static_cast<uint32_t>(descriptor->width),
                        static_cast<uint32_t>(descriptor->height), 1};
  Load<PFN_vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer")(
      cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &region);
  Load<PFN_vkEndCommandBuffer>("vkEndCommandBuffer")(cmd);
  VkSubmitInfo submit{};
  submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
  submit.commandBufferCount = 1;
  submit.pCommandBuffers = &cmd;
  Load<PFN_vkQueueSubmit>("vkQueueSubmit")(g_device.queue, 1, &submit,
                                           VK_NULL_HANDLE);
  Load<PFN_vkDeviceWaitIdle>("vkDeviceWaitIdle")(device);
  void* mapped = nullptr;
  Load<PFN_vkMapMemory>("vkMapMemory")(device, memory, 0, VK_WHOLE_SIZE, 0,
                                       &mapped);
  const auto* bytes = static_cast<const uint8_t*>(mapped);
  std::vector<uint8_t> out(bytes,
                           bytes + descriptor->width * descriptor->height * 4);
  Load<PFN_vkDestroyCommandPool>("vkDestroyCommandPool")(device, pool, nullptr);
  Load<PFN_vkDestroyBuffer>("vkDestroyBuffer")(device, buffer, nullptr);
  Load<PFN_vkFreeMemory>("vkFreeMemory")(device, memory, nullptr);
  descriptor->release_callback(descriptor->release_context);
  return out;
}

struct Case {
  CameraFormat format;
  uint32_t width;
  uint32_t height;
};

class VkPreviewTest : public testing::TestWithParam<Case> {
 public:
  static void SetUpTestSuite() {
    static const bool made = MakeDevice();
    (void)made;
  }
  void SetUp() override {
    if (g_device.device == nullptr) {
      GTEST_SKIP() << "no Vulkan device";
    }
  }
};

std::vector<uint8_t> Noise(const size_t size) {
  std::vector<uint8_t> bytes(size);
  uint32_t seed = 1;
  for (auto& b : bytes) {
    seed = seed * 1103515245U + 12345U;
    b = static_cast<uint8_t>(seed >> 16);
  }
  return bytes;
}

TEST_P(VkPreviewTest, ConvertsAsTheCpuDoes) {
  const Case c = GetParam();
  auto preview = VkPreview::Create(c.format, c.width, c.height);
  ASSERT_NE(preview, nullptr);
  EXPECT_EQ(preview->Acquire(), nullptr);  // nothing drawn yet

  const std::vector<uint8_t> picture = Noise(preview->PictureBytes());
  ASSERT_EQ(preview->Draw(picture.data()), VkPreview::Drawn::kYes);
  const std::vector<uint8_t> rgba = Read(*preview);
  ASSERT_EQ(rgba.size(), size_t{c.width} * c.height * 4);

  std::vector<uint8_t> rgb(size_t{c.width} * c.height * 3);
  camera_plugin::PictureToRgb(c.format, picture.data(),
                              static_cast<int>(c.width),
                              static_cast<int>(c.height), rgb.data());
  int worst = 0;
  size_t off = 0;
  for (size_t i = 0; i < size_t{c.width} * c.height; ++i) {
    for (size_t k = 0; k < 3; ++k) {
      const int d = std::abs(rgba[i * 4 + k] - rgb[i * 3 + k]);
      worst = std::max(worst, d);
      off += d > 1 ? 1 : 0;
    }
    ASSERT_EQ(rgba[i * 4 + 3], 255) << "pixel " << i;
  }
  // The GPU's float math and rounding to the image may differ from the CPU's
  // by one.
  EXPECT_LE(worst, 1);
  EXPECT_EQ(off, 0U);
}

INSTANTIATE_TEST_SUITE_P(
    Formats,
    VkPreviewTest,
    testing::Values(Case{CameraFormat::kYuy2, 64, 48},
                    Case{CameraFormat::kYuy2, 34, 17},
                    Case{CameraFormat::kNv12, 64, 48},
                    // Odd: the UV rows are a byte longer than the Y rows.
                    Case{CameraFormat::kNv12, 33, 17},
                    Case{CameraFormat::kMjpeg, 64, 48},
                    Case{CameraFormat::kMjpeg, 33, 17}),
    [](const testing::TestParamInfo<Case>& info) {
      return std::string(CameraFormatName(info.param.format)) + "_" +
             std::to_string(info.param.width) + "x" +
             std::to_string(info.param.height);
    });

TEST_F(VkPreviewTest, DropsAPictureWhenTheEngineHoldsEveryImage) {
  auto preview = VkPreview::Create(CameraFormat::kYuy2, 16, 16);
  ASSERT_NE(preview, nullptr);
  const std::vector<uint8_t> picture = Noise(preview->PictureBytes());
  std::vector<const FlutterDesktopGpuSurfaceDescriptor*> held;
  // Three images, each held once drawn.
  for (int i = 0; i < 3; ++i) {
    ASSERT_EQ(preview->Draw(picture.data()), VkPreview::Drawn::kYes);
    held.push_back(preview->Acquire());
    ASSERT_NE(held.back(), nullptr);
  }
  // Each a different image.
  EXPECT_NE(held[0]->handle, held[1]->handle);
  EXPECT_NE(held[1]->handle, held[2]->handle);
  EXPECT_NE(held[0]->handle, held[2]->handle);
  EXPECT_EQ(preview->Draw(picture.data()), VkPreview::Drawn::kDropped);
  // One given back is drawn to again.
  held[0]->release_callback(held[0]->release_context);
  EXPECT_EQ(preview->Draw(picture.data()), VkPreview::Drawn::kYes);
  const auto* newest = preview->Acquire();
  EXPECT_EQ(newest->handle, held[0]->handle);
  newest->release_callback(newest->release_context);
  for (size_t i = 1; i < held.size(); ++i) {
    held[i]->release_callback(held[i]->release_context);
  }
}

}  // namespace
