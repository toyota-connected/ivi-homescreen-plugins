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

// Converts frames with VkFrameRing on whatever Vulkan device the machine has,
// and compares the pixels with the same conversion done here.  Skipped without
// a device.

#include "vk_frame_ring.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <linux/udmabuf.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include <gst/allocators/gstdmabuf.h>
#include <gtest/gtest.h>

#include "dmabuf_import.h"

namespace {

using video_player_linux::VkFrameRing;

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
  const auto list = Load<PFN_vkEnumerateDeviceExtensionProperties>(
      "vkEnumerateDeviceExtensionProperties");
  uint32_t n = 0;
  list(g_device.physical, nullptr, &n, nullptr);
  std::vector<VkExtensionProperties> all(n);
  list(g_device.physical, nullptr, &n, all.data());
  for (const char* want : {VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
                           VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
                           VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME}) {
    if (std::any_of(all.begin(), all.end(), [want](const auto& e) {
          return std::strcmp(e.extensionName, want) == 0;
        })) {
      g_device.extensions.push_back(want);
    }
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
std::vector<uint8_t> Read(VkFrameRing& ring) {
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
  GstVideoFormat format;
  int width;
  int height;
  int pad;         // bytes after each row
  int extra_rows;  // after the Y plane
  const char* colorimetry;
  bool dmabuf;
  const char* group = nullptr;  // VIDEO_PLAYER_VK_GROUP
  // Picture settings, applied in the conversion.
  video_player_linux::dmabuf_import::Balance balance{};
};

class VkFrameRingTest : public testing::TestWithParam<Case> {
 public:
  static void SetUpTestSuite() {
    gst_init(nullptr, nullptr);
    static const bool made = MakeDevice();
    (void)made;
  }
  void SetUp() override {
    if (g_device.device == nullptr) {
      GTEST_SKIP() << "no Vulkan device";
    }
  }
};

// A dma-buf of |size| bytes, or -1.
int MakeDmabuf(const size_t size) {
  const int memfd = memfd_create("frame", MFD_ALLOW_SEALING | MFD_CLOEXEC);
  if (memfd < 0 || ftruncate(memfd, static_cast<off_t>(size)) != 0 ||
      fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK) != 0) {
    return -1;
  }
  const int dev = open("/dev/udmabuf", O_RDWR | O_CLOEXEC);
  udmabuf_create create{};
  create.memfd = static_cast<uint32_t>(memfd);
  create.flags = UDMABUF_FLAGS_CLOEXEC;
  create.size = size;
  const int fd = dev < 0 ? -1 : ioctl(dev, UDMABUF_CREATE, &create);
  close(memfd);
  if (dev >= 0) {
    close(dev);
  }
  return fd;
}

TEST_P(VkFrameRingTest, ConvertsLikeTheFormula) {
  const Case c = GetParam();
  const bool nv12 = c.format == GST_VIDEO_FORMAT_NV12;
  const int cw = (c.width + 1) / 2;
  const int ch = (c.height + 1) / 2;
  GstVideoInfo info;
  gst_video_info_set_format(&info, c.format, static_cast<guint>(c.width),
                            static_cast<guint>(c.height));
  ASSERT_TRUE(gst_video_colorimetry_from_string(
      &GST_VIDEO_INFO_COLORIMETRY(&info), c.colorimetry));
  gint stride[GST_VIDEO_MAX_PLANES] = {
      c.width + c.pad, (nv12 ? 2 * cw : cw) + c.pad, nv12 ? 0 : cw + c.pad, 0};
  gsize offset[GST_VIDEO_MAX_PLANES] = {};
  offset[1] = static_cast<gsize>(stride[0]) *
              static_cast<gsize>(c.height + c.extra_rows);
  offset[2] =
      nv12 ? 0
           : offset[1] + static_cast<gsize>(stride[1]) * static_cast<gsize>(ch);
  const gsize end = (nv12 ? offset[1] : offset[2]) +
                    static_cast<gsize>(stride[1]) * static_cast<gsize>(ch);
  const gsize size = (end + 4095) & ~gsize{4095};

  std::vector<uint8_t> bytes(size);
  uint32_t seed = 1;
  for (auto& b : bytes) {
    seed = seed * 1103515245U + 12345U;
    b = static_cast<uint8_t>(seed >> 16);
  }
  GstBuffer* buffer = nullptr;
  if (c.dmabuf) {
    const int fd = MakeDmabuf(size);
    if (fd < 0) {
      GTEST_SKIP() << "no /dev/udmabuf";
    }
    void* map = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ASSERT_NE(map, MAP_FAILED);
    std::memcpy(map, bytes.data(), size);
    munmap(map, size);
    GstAllocator* allocator = gst_dmabuf_allocator_new();
    buffer = gst_buffer_new();
    gst_buffer_append_memory(buffer,
                             gst_dmabuf_allocator_alloc(allocator, fd, size));
    gst_object_unref(allocator);
  } else {
    buffer = gst_buffer_new_memdup(bytes.data(), size);
  }
  gst_buffer_add_video_meta_full(
      buffer, GST_VIDEO_FRAME_FLAG_NONE, c.format, static_cast<guint>(c.width),
      static_cast<guint>(c.height), nv12 ? 2 : 3, offset, stride);

  if (c.group != nullptr) {
    setenv("VIDEO_PLAYER_VK_GROUP", c.group, 1);
  }
  const auto ring = VkFrameRing::Create(static_cast<uint32_t>(c.width),
                                        static_cast<uint32_t>(c.height));
  unsetenv("VIDEO_PLAYER_VK_GROUP");
  ASSERT_NE(ring, nullptr);
  // A hue shader is compiled in the background, and the frames before it is
  // ready are drawn without the hue: draw one to ask for it, and wait.
  ASSERT_TRUE(ring->Draw(buffer, info, c.balance));
  ring->WaitForPipelines();
  // More frames than images, so that every one is used again.
  for (int i = 0; i < 5; ++i) {
    ASSERT_TRUE(ring->Draw(buffer, info, c.balance));
  }
  const std::vector<uint8_t> got = Read(*ring);
  gst_buffer_unref(buffer);
  ASSERT_EQ(got.size(), static_cast<size_t>(c.width * c.height * 4));

  std::array<float, 9> m{};
  std::array<float, 3> o{};
  video_player_linux::dmabuf_import::YuvToRgb(GST_VIDEO_INFO_COLORIMETRY(&info),
                                              m, o);
  video_player_linux::dmabuf_import::ApplyBalance(c.balance, m, o);
  const auto chroma = [&](const int plane, int x, int y) {
    x = std::clamp(x, 0, cw - 1);
    y = std::clamp(y, 0, ch - 1);
    const size_t at =
        nv12 ? offset[1] + static_cast<size_t>(y * stride[1] + 2 * x + plane)
             : offset[1 + plane] + static_cast<size_t>(y * stride[1] + x);
    return static_cast<double>(bytes[at]);
  };
  int worst = 0;
  for (int y = 0; y < c.height; ++y) {
    for (int x = 0; x < c.width; ++x) {
      const double sx = (x + 0.5) / 2 - 0.5;
      const double sy = (y + 0.5) / 2 - 0.5;
      const int x0 = static_cast<int>(std::floor(sx));
      const int y0 = static_cast<int>(std::floor(sy));
      const double fx = sx - x0;
      const double fy = sy - y0;
      std::array<double, 3> yuv{};
      yuv[0] = bytes[static_cast<size_t>(y * stride[0] + x)];
      for (int p = 0; p < 2; ++p) {
        yuv[static_cast<size_t>(p) + 1] =
            (chroma(p, x0, y0) * (1 - fx) + chroma(p, x0 + 1, y0) * fx) *
                (1 - fy) +
            (chroma(p, x0, y0 + 1) * (1 - fx) +
             chroma(p, x0 + 1, y0 + 1) * fx) *
                fy;
      }
      const size_t at = static_cast<size_t>(y * c.width + x) * 4;
      for (size_t k = 0; k < 3; ++k) {
        double want = 0;
        for (size_t j = 0; j < 3; ++j) {
          want += static_cast<double>(m[j * 3 + k]) *
                  (yuv[j] / 255.0 - static_cast<double>(o[j]));
        }
        const int rounded =
            static_cast<int>(std::lround(std::clamp(want, 0.0, 1.0) * 255.0));
        worst = std::max(worst, std::abs(rounded - got[at + k]));
      }
      ASSERT_EQ(got[at + 3], 255);
    }
  }
  EXPECT_LE(worst, 1);
}

INSTANTIATE_TEST_SUITE_P(
    Frames,
    VkFrameRingTest,
    testing::Values(
        Case{GST_VIDEO_FORMAT_NV12, 64, 48, 0, 0, "bt709", false},
        Case{GST_VIDEO_FORMAT_NV12, 101, 67, 27, 5, "bt601", false},
        Case{GST_VIDEO_FORMAT_I420, 64, 48, 0, 0, "bt709", false},
        Case{GST_VIDEO_FORMAT_I420, 101, 67, 13, 3, "1:4:0:0", false},
        Case{GST_VIDEO_FORMAT_NV12, 1, 1, 0, 0, "bt709", false},
        Case{GST_VIDEO_FORMAT_NV12, 18, 3, 0, 0, "bt709", false},
        Case{GST_VIDEO_FORMAT_NV12, 256, 130, 0, 6, "bt709", true},
        Case{GST_VIDEO_FORMAT_NV12, 250, 66, 6, 1, "bt2020", true},
        Case{GST_VIDEO_FORMAT_NV12, 101, 67, 27, 5, "bt709", true},
        Case{GST_VIDEO_FORMAT_I420, 256, 64, 0, 2, "bt601", true},
        Case{GST_VIDEO_FORMAT_I420, 102, 66, 1, 0, "bt601", true},
        // Other group sizes, with frames that do not fill the
        // last group.
        Case{GST_VIDEO_FORMAT_NV12, 101, 67, 27, 5, "bt709", false, "16x16"},
        Case{GST_VIDEO_FORMAT_I420, 101, 67, 13, 3, "bt709", false, "4x2"},
        Case{GST_VIDEO_FORMAT_NV12, 250, 66, 6, 1, "bt709", true, "1x1"},
        // Picture settings: without a hue, then with one, which takes the
        // other shader.
        Case{GST_VIDEO_FORMAT_NV12,
             101,
             67,
             27,
             5,
             "bt709",
             false,
             nullptr,
             {0.15f, 1.3f, 0.6f, 0.0f}},
        Case{GST_VIDEO_FORMAT_I420,
             64,
             48,
             0,
             0,
             "bt709",
             false,
             nullptr,
             {-0.1f, 0.8f, 1.4f, 0.0f}},
        Case{GST_VIDEO_FORMAT_NV12,
             101,
             67,
             27,
             5,
             "bt709",
             false,
             nullptr,
             {0.0f, 1.0f, 1.0f, 0.3f}},
        Case{GST_VIDEO_FORMAT_I420,
             101,
             67,
             13,
             3,
             "bt601",
             false,
             nullptr,
             {0.1f, 1.2f, 0.7f, -0.6f}},
        Case{GST_VIDEO_FORMAT_NV12,
             256,
             130,
             0,
             6,
             "bt709",
             true,
             nullptr,
             {0.0f, 1.0f, 1.0f, 1.0f}}));

// An NV12 buffer of |frame_w| x |frame_h| filled from |bytes|, described as
// |told_w| x |told_h| with the same planes.
GstBuffer* Nv12Buffer(const std::vector<uint8_t>& bytes,
                      const int frame_w,
                      const int frame_h,
                      const int told_w,
                      const int told_h,
                      const bool dmabuf) {
  gint stride[GST_VIDEO_MAX_PLANES] = {frame_w, frame_w, 0, 0};
  gsize offset[GST_VIDEO_MAX_PLANES] = {};
  offset[1] = static_cast<gsize>(frame_w) * static_cast<gsize>(frame_h);
  GstBuffer* buffer = nullptr;
  if (dmabuf) {
    const int fd = MakeDmabuf(bytes.size());
    if (fd < 0) {
      return nullptr;
    }
    void* map =
        mmap(nullptr, bytes.size(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
      close(fd);
      return nullptr;
    }
    std::memcpy(map, bytes.data(), bytes.size());
    munmap(map, bytes.size());
    GstAllocator* allocator = gst_dmabuf_allocator_new();
    buffer = gst_buffer_new();
    gst_buffer_append_memory(
        buffer, gst_dmabuf_allocator_alloc(allocator, fd, bytes.size()));
    gst_object_unref(allocator);
  } else {
    buffer = gst_buffer_new_memdup(bytes.data(), bytes.size());
  }
  gst_buffer_add_video_meta_full(buffer, GST_VIDEO_FRAME_FLAG_NONE,
                                 GST_VIDEO_FORMAT_NV12,
                                 static_cast<guint>(told_w),
                                 static_cast<guint>(told_h), 2, offset, stride);
  return buffer;
}

// A decoder that delivers whole coding blocks: 640x368 frames for a 640x360
// picture.  The picture comes out as it does from a frame described as
// 640x360 with the same planes, which ConvertsLikeTheFormula covers.
TEST_F(VkFrameRingTest, LeavesOutAFramesPadding) {
  constexpr int kFrameW = 64;
  constexpr int kFrameH = 48;
  constexpr int kW = 56;
  constexpr int kH = 40;
  std::vector<uint8_t> bytes(8192);
  uint32_t seed = 7;
  for (auto& b : bytes) {
    seed = seed * 1103515245U + 12345U;
    b = static_cast<uint8_t>(seed >> 16);
  }
  for (const bool dmabuf : {false, true}) {
    GstBuffer* padded =
        Nv12Buffer(bytes, kFrameW, kFrameH, kFrameW, kFrameH, dmabuf);
    GstBuffer* exact = Nv12Buffer(bytes, kFrameW, kFrameH, kW, kH, dmabuf);
    if (padded == nullptr || exact == nullptr) {
      continue;  // no /dev/udmabuf
    }
    GstVideoInfo frame_info;
    gst_video_info_set_format(&frame_info, GST_VIDEO_FORMAT_NV12, kFrameW,
                              kFrameH);
    GstVideoInfo picture_info;
    gst_video_info_set_format(&picture_info, GST_VIDEO_FORMAT_NV12, kW, kH);

    const auto ring = VkFrameRing::Create(kW, kH);
    ASSERT_NE(ring, nullptr);
    ASSERT_TRUE(ring->Draw(padded, frame_info));
    const std::vector<uint8_t> got = Read(*ring);
    ASSERT_TRUE(ring->Draw(exact, picture_info));
    const std::vector<uint8_t> want = Read(*ring);
    gst_buffer_unref(padded);
    gst_buffer_unref(exact);
    ASSERT_EQ(got.size(), static_cast<size_t>(kW * kH * 4));
    EXPECT_EQ(got, want) << (dmabuf ? "dma-buf" : "system memory");
  }
}

// Column NV12, as a Raspberry Pi's HEVC decoder writes it: the picture is the
// one the same samples give as plain NV12, which ConvertsLikeTheFormula covers.
TEST_F(VkFrameRingTest, ColumnsComeOutAsPlainNv12) {
  const GstVideoFormat column = gst_video_format_from_string("NV12_128C8");
  if (column == GST_VIDEO_FORMAT_UNKNOWN) {
    GTEST_SKIP() << "GStreamer has no column NV12";
  }
  struct Size {
    int width;
    int height;
    int rows;  // luma rows a column, a multiple of 8
  };
  video_player_linux::dmabuf_import::Balance hue;
  hue.hue = 0.3f;
  for (const Size s : {Size{128, 32, 32}, Size{384, 64, 64}, Size{400, 48, 48},
                       Size{270, 50, 56}, Size{131, 35, 48}, Size{16, 2, 8}}) {
    const int across = (s.width + 127) / 128;
    const auto columns = static_cast<size_t>(across * 128);
    const auto rows = static_cast<size_t>(s.rows);
    std::vector<uint8_t> plain(columns * rows * 3 / 2);
    uint32_t seed = 11;
    for (auto& b : plain) {
      seed = seed * 1103515245U + 12345U;
      b = static_cast<uint8_t>(seed >> 16);
    }
    std::vector<uint8_t> tiled(plain.size());
    const size_t luma = columns * rows;
    for (size_t y = 0; y < rows * 3 / 2; ++y) {
      const bool uv = y >= rows;
      const size_t row = uv ? y - rows : y;
      const size_t high = uv ? rows / 2 : rows;
      for (size_t x = 0; x < columns; ++x) {
        tiled[(uv ? luma : 0) + x / 128 * 128 * high + row * 128 + x % 128] =
            plain[y * columns + x];
      }
    }
    GstVideoInfo info;
    gst_video_info_set_format(&info, GST_VIDEO_FORMAT_NV12,
                              static_cast<guint>(s.width),
                              static_cast<guint>(s.height));
    GstVideoInfo column_info;
    gst_video_info_set_format(&column_info, column, static_cast<guint>(s.width),
                              static_cast<guint>(s.height));
    gsize offset[GST_VIDEO_MAX_PLANES] = {0, luma, 0, 0};
    gint stride[GST_VIDEO_MAX_PLANES] = {static_cast<gint>(columns),
                                         static_cast<gint>(columns), 0, 0};
    GstBuffer* want_buffer = gst_buffer_new_memdup(plain.data(), plain.size());
    gst_buffer_add_video_meta_full(
        want_buffer, GST_VIDEO_FRAME_FLAG_NONE, GST_VIDEO_FORMAT_NV12,
        static_cast<guint>(s.width), static_cast<guint>(s.height), 2, offset,
        stride);
    stride[0] = stride[1] =
        static_cast<gint>(GST_VIDEO_TILE_MAKE_STRIDE(across, s.rows / 8));
    for (const bool dmabuf : {false, true}) {
      GstBuffer* buffer = gst_buffer_new();
      if (dmabuf) {
        // A buffer a plane, with the last page of each left over.
        GstAllocator* allocator = gst_dmabuf_allocator_new();
        const std::array<size_t, 3> at = {0, luma, tiled.size()};
        for (size_t p = 0; p < 2; ++p) {
          const size_t used = at[p + 1] - at[p];
          const size_t size = (used + 4095) & ~size_t{4095};
          const int fd = MakeDmabuf(size);
          if (fd < 0) {
            break;
          }
          void* map =
              mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
          ASSERT_NE(map, MAP_FAILED);
          std::memcpy(map, tiled.data() + at[p], used);
          munmap(map, size);
          GstMemory* memory = gst_dmabuf_allocator_alloc(allocator, fd, size);
          gst_memory_resize(memory, 0, used);
          gst_buffer_append_memory(buffer, memory);
        }
        gst_object_unref(allocator);
        if (gst_buffer_n_memory(buffer) != 2) {
          gst_buffer_unref(buffer);
          continue;  // no /dev/udmabuf
        }
      } else {
        gst_buffer_append_memory(
            buffer, gst_allocator_alloc(nullptr, tiled.size(), nullptr));
        gst_buffer_fill(buffer, 0, tiled.data(), tiled.size());
      }
      gst_buffer_add_video_meta_full(buffer, GST_VIDEO_FRAME_FLAG_NONE, column,
                                     static_cast<guint>(s.width),
                                     static_cast<guint>(s.height), 2, offset,
                                     stride);
      for (const auto& balance :
           {video_player_linux::dmabuf_import::Balance{}, hue}) {
        std::array<std::vector<uint8_t>, 2> got;
        size_t i = 0;
        for (const auto& [frame, frame_info] :
             {std::pair{want_buffer, &info}, std::pair{buffer, &column_info}}) {
          const auto ring = VkFrameRing::Create(
              static_cast<uint32_t>(s.width), static_cast<uint32_t>(s.height));
          ASSERT_NE(ring, nullptr);
          ASSERT_TRUE(ring->Draw(frame, *frame_info, balance));
          ring->WaitForPipelines();
          for (int k = 0; k < 4; ++k) {
            ASSERT_TRUE(ring->Draw(frame, *frame_info, balance));
          }
          got[i++] = Read(*ring);
        }
        ASSERT_EQ(got[0].size(), static_cast<size_t>(s.width * s.height * 4));
        EXPECT_EQ(got[0], got[1])
            << s.width << "x" << s.height << " rows " << s.rows
            << (dmabuf ? " dma-buf" : " system memory")
            << (balance.hue != 0.0f ? " hue" : "");
      }
      gst_buffer_unref(buffer);
    }
    gst_buffer_unref(want_buffer);
  }
}

// A stream that changes size: each image takes the size of the frame drawn to
// it, and one the engine still holds is left alone.
TEST_F(VkFrameRingTest, FollowsAStreamThatChangesSize) {
  const auto frame = [](const int w, const int h, const uint32_t salt) {
    std::vector<uint8_t> bytes(static_cast<size_t>(w * h) * 3 / 2);
    uint32_t seed = salt;
    for (auto& b : bytes) {
      seed = seed * 1103515245U + 12345U;
      b = static_cast<uint8_t>(seed >> 16);
    }
    return Nv12Buffer(bytes, w, h, w, h, false);
  };
  const auto info_of = [](const int w, const int h) {
    GstVideoInfo info;
    gst_video_info_set_format(&info, GST_VIDEO_FORMAT_NV12,
                              static_cast<guint>(w), static_cast<guint>(h));
    return info;
  };
  const auto ring = VkFrameRing::Create(256, 128);
  ASSERT_NE(ring, nullptr);
  uint32_t salt = 3;
  // Smaller, larger than at first, and back.
  for (const auto& [w, h] : std::vector<std::pair<int, int>>{
           {256, 128}, {128, 64}, {384, 256}, {256, 128}}) {
    GstBuffer* buffer = frame(w, h, ++salt);
    const GstVideoInfo info = info_of(w, h);
    // What the engine shows meanwhile.
    const auto* shown = ring->Acquire();
    const size_t shown_width = shown != nullptr ? shown->width : 0;
    const uint64_t shown_image =
        shown != nullptr
            ? static_cast<const FlutterDesktopVulkanImage*>(shown->handle)
                  ->image
            : 0;
    ring->SetSize(static_cast<uint32_t>(w), static_cast<uint32_t>(h));
    // More than there are images.
    for (int i = 0; i < 5; ++i) {
      ASSERT_TRUE(ring->Draw(buffer, info)) << w << "x" << h;
    }
    if (shown != nullptr) {
      EXPECT_EQ(shown->width, shown_width);
      EXPECT_EQ(
          static_cast<const FlutterDesktopVulkanImage*>(shown->handle)->image,
          shown_image);
      shown->release_callback(shown->release_context);
    }
    const std::vector<uint8_t> got = Read(*ring);
    const auto fresh =
        VkFrameRing::Create(static_cast<uint32_t>(w), static_cast<uint32_t>(h));
    ASSERT_NE(fresh, nullptr);
    ASSERT_TRUE(fresh->Draw(buffer, info));
    const std::vector<uint8_t> want = Read(*fresh);
    gst_buffer_unref(buffer);
    ASSERT_EQ(got.size(), static_cast<size_t>(w * h * 4));
    EXPECT_EQ(got, want) << w << "x" << h;
  }
}

// A frame smaller than the picture, or larger by more than padding, is not
// one this ring was made for.
TEST_F(VkFrameRingTest, RefusesAFrameOfAnotherSize) {
  std::vector<uint8_t> bytes(256 * 128 * 2);
  const auto ring = VkFrameRing::Create(128, 64);
  ASSERT_NE(ring, nullptr);
  for (const auto& [w, h] : std::vector<std::pair<int, int>>{
           {120, 64}, {128, 56}, {192, 64}, {128, 128}}) {
    GstBuffer* buffer = Nv12Buffer(bytes, w, h, w, h, false);
    GstVideoInfo info;
    gst_video_info_set_format(&info, GST_VIDEO_FORMAT_NV12,
                              static_cast<guint>(w), static_cast<guint>(h));
    EXPECT_FALSE(ring->Draw(buffer, info)) << w << "x" << h;
    gst_buffer_unref(buffer);
  }
  // The most that is padding.
  GstBuffer* buffer = Nv12Buffer(bytes, 191, 127, 191, 127, false);
  GstVideoInfo info;
  gst_video_info_set_format(&info, GST_VIDEO_FORMAT_NV12, 191, 127);
  EXPECT_TRUE(ring->Draw(buffer, info));
  gst_buffer_unref(buffer);
}

// Planes that reach past the end of the dma-buf are not read by the GPU.
TEST_F(VkFrameRingTest, RefusesPlanesPastTheEnd) {
  const int fd = MakeDmabuf(4096);
  if (fd < 0) {
    GTEST_SKIP() << "no /dev/udmabuf";
  }
  GstVideoInfo info;
  gst_video_info_set_format(&info, GST_VIDEO_FORMAT_NV12, 256, 128);
  GstAllocator* allocator = gst_dmabuf_allocator_new();
  GstBuffer* buffer = gst_buffer_new();
  gst_buffer_append_memory(buffer,
                           gst_dmabuf_allocator_alloc(allocator, fd, 4096));
  gst_object_unref(allocator);
  const auto ring = VkFrameRing::Create(256, 128);
  ASSERT_NE(ring, nullptr);
  EXPECT_FALSE(ring->Draw(buffer, info));
  EXPECT_EQ(ring->Acquire(), nullptr);
  gst_buffer_unref(buffer);
}

}  // namespace
