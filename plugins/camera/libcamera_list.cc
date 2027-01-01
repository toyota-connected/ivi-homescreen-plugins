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

#include "libcamera_list.h"

#include <fcntl.h>
#include <linux/videodev2.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include <libcamera/version.h>

#include "libcamera_formats.h"
#include "logging/logging.h"

namespace camera_plugin {

namespace {

// The rates a camera without an image processor, a USB one, has in |size|.
// libcamera does not tell them, and uncompressed pictures can be far slower
// than MJPEG, so they are asked of its V4L2 device.  Empty for other cameras.
std::vector<CameraRate> DeviceRates(const std::vector<int>& devices,
                                    const uint32_t fourcc,
                                    const libcamera::Size& size) {
  std::vector<CameraRate> rates;
  for (const int fd : devices) {
    v4l2_frmivalenum interval{};
    interval.pixel_format = fourcc;
    interval.width = size.width;
    interval.height = size.height;
    while (ioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &interval) == 0 &&
           interval.type == V4L2_FRMIVAL_TYPE_DISCRETE) {
      // An interval is a rate upside down.
      rates.push_back(
          {interval.discrete.denominator, interval.discrete.numerator});
      ++interval.index;
    }
    if (!rates.empty()) {
      break;
    }
  }
  return rates;
}

std::string Location(const libcamera::Camera& camera) {
  const auto location =
      camera.properties().get(libcamera::properties::Location);
  if (!location) {
    return {};
  }
  // Renamed in 0.8, from CameraLocationFront and so on.
#if LIBCAMERA_VERSION_MAJOR == 0 && LIBCAMERA_VERSION_MINOR < 8
  constexpr int32_t kFront = libcamera::properties::CameraLocationFront;
  constexpr int32_t kBack = libcamera::properties::CameraLocationBack;
#else
  constexpr int32_t kFront = libcamera::properties::LocationFront;
  constexpr int32_t kBack = libcamera::properties::LocationBack;
#endif
  return *location == kFront ? "front" : *location == kBack ? "back" : "";
}

}  // namespace

std::vector<int> OpenDevices(const libcamera::Camera& camera) {
  std::vector<int> fds;
  const auto numbers =
      camera.properties().get(libcamera::properties::SystemDevices);
  if (!numbers) {
    return fds;
  }
  for (const int64_t number : *numbers) {
    const auto device = static_cast<dev_t>(number);
    const std::string path = "/dev/char/" + std::to_string(major(device)) +
                             ":" + std::to_string(minor(device));
    if (const int fd = open(path.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC);
        fd >= 0) {
      fds.push_back(fd);
    }
  }
  return fds;
}

LibcameraList::LibcameraList() = default;

LibcameraList::~LibcameraList() {
  if (manager_) {
    manager_->stop();
  }
}

bool LibcameraList::Start() {
  if (manager_) {
    return true;
  }
  auto manager = std::make_unique<libcamera::CameraManager>();
  if (const int res = manager->start(); res != 0) {
    ihs::log::error("[camera_plugin] cannot start libcamera: {}",
                    std::strerror(-res));
    return false;
  }
  manager_ = std::move(manager);
  ihs::log::debug("[camera_plugin] libcamera {}",
                  libcamera::CameraManager::version());
  return true;
}

std::vector<LibcameraInfo> LibcameraList::List() const {
  std::vector<LibcameraInfo> list;
  if (!manager_) {
    return list;
  }
  for (const auto& camera : manager_->cameras()) {
    const auto& properties = camera->properties();
    LibcameraInfo info;
    info.id = camera->id();
    if (const auto model = properties.get(libcamera::properties::Model)) {
      info.model = std::string(model->data(), model->size());
    }
    info.location = Location(*camera);
    info.rotation = properties.get(libcamera::properties::Rotation).value_or(0);
    list.push_back(std::move(info));
  }
  return list;
}

std::shared_ptr<libcamera::Camera> LibcameraList::Get(
    const std::string& id) const {
  return manager_ ? manager_->get(id) : nullptr;
}

// static
std::vector<CameraOffer> LibcameraList::Offers(
    const libcamera::Camera& camera) {
  std::vector<CameraOffer> offers;
  // It is not const in libcamera, though it changes nothing.
  const auto config =
      const_cast<libcamera::Camera&>(camera)  // NOLINT(*-const-cast)
          .generateConfiguration({libcamera::StreamRole::VideoRecording});
  if (!config || config->empty()) {
    return offers;
  }
  const std::vector<int> devices = OpenDevices(camera);
  const libcamera::StreamFormats& formats = config->at(0).formats();
  const auto known = formats.pixelformats();
  for (const auto& [format, pixel] : Formats()) {
    if (std::find(known.begin(), known.end(), pixel) == known.end()) {
      continue;
    }
    const uint32_t fourcc = format == CameraFormat::kYuy2 ? V4L2_PIX_FMT_YUYV
                            : format == CameraFormat::kNv12
                                ? V4L2_PIX_FMT_NV12
                                : V4L2_PIX_FMT_MJPEG;
    const auto add = [&](const libcamera::Size& min,
                         const libcamera::Size& max) {
      CameraOffer offer;
      offer.format = format;
      offer.min_size = {min.width, min.height};
      offer.max_size = {max.width, max.height};
      offer.rates = DeviceRates(devices, fourcc, max);
      if (offer.rates.empty()) {
        // libcamera is asked for any, and comes as near as it can.
        offer.min_rate = CameraRate{1, 1};
        offer.max_rate = CameraRate{120, 1};
      }
      offers.push_back(std::move(offer));
    };
    const libcamera::SizeRange range = formats.range(pixel);
    if (range.hStep != 0 && range.vStep != 0 && range.min != range.max) {
      add(range.min, range.max);
      continue;
    }
    for (const libcamera::Size& size : formats.sizes(pixel)) {
      add(size, size);
    }
  }
  for (const int fd : devices) {
    close(fd);
  }
  return offers;
}

std::unique_ptr<libcamera::CameraConfiguration> Configure(
    libcamera::Camera& camera,
    const CameraMode& mode) {
  auto config =
      camera.generateConfiguration({libcamera::StreamRole::VideoRecording});
  if (!config || config->empty()) {
    return nullptr;
  }
  libcamera::StreamConfiguration& stream = config->at(0);
  for (const auto& [format, pixel] : Formats()) {
    if (format == mode.format) {
      stream.pixelFormat = pixel;
    }
  }
  const libcamera::PixelFormat wanted = stream.pixelFormat;
  stream.size = {mode.size.width, mode.size.height};
  stream.stride = 0;
  stream.bufferCount = 4;
  if (mode.format != CameraFormat::kMjpeg) {
    // What the preview, pictures and videos take it for: BT.601, limited range.
    stream.colorSpace = libcamera::ColorSpace::Smpte170m;
  }
  // Flips a sensor mounted upside down, as camera_placement.h counts on.
  config->orientation = libcamera::Orientation::Rotate0;
  if (config->validate() == libcamera::CameraConfiguration::Invalid ||
      stream.pixelFormat != wanted) {
    return nullptr;
  }
  return config;
}

}  // namespace camera_plugin
