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

#include "libcamera_still.h"

#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>

#include <libcamera/libcamera.h>
#include <libcamera/version.h>

#include "exposure_settler.h"
#include "logging/logging.h"

namespace camera_plugin {

namespace {

// How long a capture may take in all: the rear camera of a PinePhone Pro has
// been seen to take over a second a frame before its exposure is limited.
constexpr auto kCaptureTimeout = std::chrono::seconds(15);
// Frames of 1/30 s at most, asked for in the first requests: rkisp1 ignores
// the controls given to start(), and without a limit the exposure can grow
// to over a second a frame.
constexpr int64_t kFrameDuration = 33333;
constexpr unsigned int kBufferCount = 4;

// The turn left in an orientation libcamera gives, as the Rotation
// property counts it.  Mirrored ones are not asked for.
int OrientationDegrees(const libcamera::Orientation orientation) {
  switch (orientation) {
    case libcamera::Orientation::Rotate90:
    case libcamera::Orientation::Rotate90Mirror:
      return 90;
    case libcamera::Orientation::Rotate180:
    case libcamera::Orientation::Rotate180Mirror:
      return 180;
    case libcamera::Orientation::Rotate270:
    case libcamera::Orientation::Rotate270Mirror:
      return 270;
    default:
      return 0;
  }
}

std::string LensFacing(const libcamera::Camera& camera) {
  if (const auto location =
          camera.properties().get(libcamera::properties::Location)) {
    // Renamed in 0.8, from CameraLocationFront and so on.
#if LIBCAMERA_VERSION_MAJOR == 0 && LIBCAMERA_VERSION_MINOR < 8
    constexpr int32_t kFront = libcamera::properties::CameraLocationFront;
    constexpr int32_t kBack = libcamera::properties::CameraLocationBack;
#else
    constexpr int32_t kFront = libcamera::properties::LocationFront;
    constexpr int32_t kBack = libcamera::properties::LocationBack;
#endif
    if (*location == kFront) {
      return "front";
    }
    if (*location == kBack) {
      return "back";
    }
  }
  return "external";
}

StillCameraInfo Describe(const libcamera::Camera& camera) {
  StillCameraInfo info;
  info.id = camera.id();
  info.lens_facing = LensFacing(camera);
  info.rotation =
      camera.properties().get(libcamera::properties::Rotation).value_or(0);
  return info;
}

// The sensor's lowest gain, or 1 where libcamera does not say.
double MinGain(const libcamera::Camera& camera) {
  const auto& controls = camera.controls();
  const auto it = controls.find(&libcamera::controls::AnalogueGain);
  if (it == controls.end() ||
      it->second.min().type() != libcamera::ControlTypeFloat) {
    return 1.0;
  }
  const double gain = it->second.min().get<float>();
  return gain > 0.0 ? gain : 1.0;
}

}  // namespace

struct StillCameras::Impl {
  mutable std::mutex mutex;
  std::unique_ptr<libcamera::CameraManager> manager;
  bool started{};
};

StillCameras& StillCameras::Get() {
  static StillCameras cameras;
  return cameras;
}

StillCameras::StillCameras() : impl_(std::make_unique<Impl>()) {}

StillCameras::~StillCameras() {
  Stop();
}

bool StillCameras::Start() {
  const std::lock_guard lock(impl_->mutex);
  if (impl_->started) {
    return true;
  }
  impl_->manager = std::make_unique<libcamera::CameraManager>();
  if (const int res = impl_->manager->start(); res != 0) {
    ihs::log::error("[camera_plugin] cannot start libcamera: {}",
                    std::strerror(-res));
    impl_->manager.reset();
    return false;
  }
  impl_->started = true;
  ihs::log::debug("[camera_plugin] libcamera {}",
                  libcamera::CameraManager::version());
  return true;
}

void StillCameras::Stop() {
  const std::lock_guard lock(impl_->mutex);
  if (impl_->started) {
    impl_->manager->stop();
  }
  impl_->manager.reset();
  impl_->started = false;
}

// static
std::string StillCameras::Version() {
  return libcamera::CameraManager::version();
}

std::vector<StillCameraInfo> StillCameras::List() const {
  const std::lock_guard lock(impl_->mutex);
  std::vector<StillCameraInfo> list;
  if (impl_->started) {
    for (const auto& camera : impl_->manager->cameras()) {
      list.push_back(Describe(*camera));
    }
  }
  return list;
}

std::optional<StillCameraInfo> StillCameras::Find(const std::string& id) const {
  const std::lock_guard lock(impl_->mutex);
  if (!impl_->started) {
    return std::nullopt;
  }
  if (const auto camera = impl_->manager->get(id)) {
    return Describe(*camera);
  }
  return std::nullopt;
}

struct StillCamera::Impl {
  std::shared_ptr<libcamera::Camera> camera;

  // One capture's state, shared with libcamera's thread.
  std::mutex mutex;
  std::condition_variable done_cv;
  bool done{};
  bool canceled{};
  int frames{};
  ExposureSettler settler;
  // The sensor's lowest gain.
  double min_gain{1.0};
  StillOptions options;
  libcamera::StreamConfiguration config;
  std::optional<StillFrame> frame;
  // Each buffer's planes, mapped.
  std::map<const libcamera::FrameBuffer*, std::vector<const uint8_t*>> planes;

  void OnRequest(libcamera::Request* request);
  void Copy(const libcamera::FrameBuffer* buffer);
  // The mean luma of some of the picture's pixels, 0 to 255.
  double SampleLuma(const libcamera::FrameBuffer* buffer) const;
};

StillCamera::StillCamera() : impl_(std::make_unique<Impl>()) {}

StillCamera::~StillCamera() {
  if (impl_->camera) {
    impl_->camera->release();
  }
}

std::unique_ptr<StillCamera> StillCamera::Open(const std::string& id,
                                               std::string* error) {
  auto& cameras = StillCameras::Get();
  if (!cameras.Start()) {
    *error = "libcamera could not start.";
    return nullptr;
  }
  std::shared_ptr<libcamera::Camera> camera;
  {
    const std::lock_guard lock(cameras.impl_->mutex);
    camera = cameras.impl_->manager->get(id);
  }
  if (!camera) {
    *error = "No camera by this name.";
    return nullptr;
  }
  if (const int res = camera->acquire(); res != 0) {
    *error = std::string("The camera is in use: ") + std::strerror(-res);
    return nullptr;
  }
  std::unique_ptr<StillCamera> still(new StillCamera());
  still->impl_->camera = std::move(camera);
  return still;
}

void StillCamera::Impl::Copy(const libcamera::FrameBuffer* buffer) {
  const auto it = planes.find(buffer);
  if (it == planes.end() || it->second.empty()) {
    return;
  }
  const uint32_t width = config.size.width;
  const uint32_t height = config.size.height;
  const uint32_t stride = config.stride;
  const uint8_t* y = it->second[0];
  StillFrame out;
  out.width = width;
  out.height = height;
  out.y.resize(static_cast<size_t>(width) * height);
  out.uv.resize(static_cast<size_t>(width) * (height / 2));
  if (config.pixelFormat == libcamera::formats::YUYV) {
    // Y0 U Y1 V: the luma of each pixel, and the chroma of each pair from
    // the even rows.
    for (uint32_t row = 0; row < height; ++row) {
      const uint8_t* in = y + static_cast<size_t>(row) * stride;
      uint8_t* luma = out.y.data() + static_cast<size_t>(row) * width;
      for (uint32_t x = 0; x < width; ++x) {
        luma[x] = in[x * 2];
      }
      if ((row & 1) == 0 && row / 2 < height / 2) {
        uint8_t* chroma = out.uv.data() + static_cast<size_t>(row / 2) * width;
        for (uint32_t x = 0; x + 1 < width; x += 2) {
          chroma[x] = in[x * 2 + 1];
          chroma[x + 1] = in[x * 2 + 3];
        }
      }
    }
    frame = std::move(out);
    return;
  }
  // NV12 in one plane or two.
  const uint8_t* uv = it->second.size() > 1
                          ? it->second[1]
                          : y + static_cast<size_t>(stride) * height;
  for (uint32_t row = 0; row < height; ++row) {
    std::memcpy(out.y.data() + static_cast<size_t>(row) * width,
                y + static_cast<size_t>(row) * stride, width);
  }
  for (uint32_t row = 0; row < height / 2; ++row) {
    std::memcpy(out.uv.data() + static_cast<size_t>(row) * width,
                uv + static_cast<size_t>(row) * stride, width);
  }
  frame = std::move(out);
}

double StillCamera::Impl::SampleLuma(
    const libcamera::FrameBuffer* buffer) const {
  const auto it = planes.find(buffer);
  if (it == planes.end() || it->second.empty()) {
    return 0.0;
  }
  const size_t step = config.pixelFormat == libcamera::formats::YUYV ? 2 : 1;
  uint64_t sum = 0;
  uint64_t count = 0;
  for (size_t row = 0; row < config.size.height; row += 16) {
    const uint8_t* luma = it->second[0] + row * config.stride;
    for (size_t x = 0; x < config.size.width; x += 8) {
      sum += luma[x * step];
      ++count;
    }
  }
  return count == 0 ? 0.0
                    : static_cast<double>(sum) / static_cast<double>(count);
}

void StillCamera::Impl::OnRequest(libcamera::Request* request) {
  if (request->status() == libcamera::Request::RequestCancelled) {
    return;
  }
  const std::lock_guard lock(mutex);
  if (done) {
    return;
  }
  const libcamera::FrameBuffer* buffer = request->buffers().begin()->second;
  if (buffer->metadata().status != libcamera::FrameMetadata::FrameSuccess) {
    // Not a frame to keep, nor to count.
    request->reuse(libcamera::Request::ReuseBuffers);
    camera->queueRequest(request);
    return;
  }
  ++frames;
  // Not every pipeline says whether it has converged: then the frames tell.
  const auto time = request->metadata().get(libcamera::controls::ExposureTime);
  const auto gain = request->metadata().get(libcamera::controls::AnalogueGain);
  std::optional<double> exposure;
  if (time && gain) {
    exposure = static_cast<double>(*time) * static_cast<double>(*gain);
  }
  bool converged = settler.Add(SampleLuma(buffer), exposure);
  // AeState from 0.5 on, AeLocked before.
#if LIBCAMERA_VERSION_MAJOR == 0 && LIBCAMERA_VERSION_MINOR < 5
  if (const auto locked =
          request->metadata().get(libcamera::controls::AeLocked)) {
    converged = *locked;
  }
#else
  if (const auto state =
          request->metadata().get(libcamera::controls::AeState)) {
    converged = *state == libcamera::controls::AeStateConverged;
  }
#endif
  if ((frames >= options.min_frames && converged) ||
      frames >= options.max_frames) {
    ihs::log::debug("[camera_plugin] picture after {} frames{}", frames,
                    converged ? "" : ", exposure not settled");
    Copy(buffer);
    if (frame && gain) {
      frame->gain = static_cast<double>(*gain) / min_gain;
    }
    done = true;
    done_cv.notify_all();
    return;
  }
  request->reuse(libcamera::Request::ReuseBuffers);
  camera->queueRequest(request);
}

void StillCamera::Cancel() {
  const std::lock_guard lock(impl_->mutex);
  impl_->canceled = true;
  impl_->done_cv.notify_all();
}

std::optional<StillFrame> StillCamera::Capture(const StillOptions& options,
                                               std::string* error) {
  Impl& s = *impl_;
  {
    const std::lock_guard lock(s.mutex);
    if (s.canceled) {
      *error = "The capture was canceled.";
      return std::nullopt;
    }
  }
  auto config =
      s.camera->generateConfiguration({libcamera::StreamRole::StillCapture});
  if (!config || config->empty()) {
    *error = "The camera has no still configuration.";
    return std::nullopt;
  }
  libcamera::StreamConfiguration& stream_config = config->at(0);
  const libcamera::Size still_size = stream_config.size;
  // NV12, or else YUYV from a USB camera, which has no converter.
  bool valid = false;
  for (const auto& format :
       {libcamera::formats::NV12, libcamera::formats::YUYV}) {
    stream_config.pixelFormat = format;
    stream_config.size = options.width == 0 || options.height == 0
                             ? still_size
                             : libcamera::Size(options.width, options.height);
    stream_config.bufferCount = kBufferCount;
    // Upright: libcamera flips the sensor where it can, and says in
    // |orientation| how far it fell short.
    config->orientation = libcamera::Orientation::Rotate0;
    if (config->validate() != libcamera::CameraConfiguration::Invalid &&
        stream_config.pixelFormat == format) {
      valid = true;
      break;
    }
  }
  if (!valid) {
    *error = "The camera gives neither NV12 nor YUYV pictures.";
    return std::nullopt;
  }
  const int rotation = OrientationDegrees(config->orientation);
  const bool full_range =
      stream_config.colorSpace &&
      stream_config.colorSpace->range == libcamera::ColorSpace::Range::Full;
  ihs::log::debug("[camera_plugin] capture {}, still to turn {}",
                  stream_config.toString(), rotation);
  if (const int res = s.camera->configure(config.get()); res != 0) {
    *error = std::string("Cannot configure the camera: ") + std::strerror(-res);
    return std::nullopt;
  }
  libcamera::Stream* stream = stream_config.stream();
  libcamera::FrameBufferAllocator allocator(s.camera);
  if (allocator.allocate(stream) < 0) {
    *error = "Cannot allocate camera buffers.";
    return std::nullopt;
  }

  // Map each buffer's planes, a descriptor once.
  std::vector<std::pair<void*, size_t>> maps;
  s.planes.clear();
  for (const auto& buffer : allocator.buffers(stream)) {
    std::map<int, std::pair<const uint8_t*, size_t>> by_fd;
    for (const auto& plane : buffer->planes()) {
      auto& entry = by_fd[plane.fd.get()];
      entry.second =
          std::max<size_t>(entry.second, plane.offset + plane.length);
    }
    for (auto& [fd, entry] : by_fd) {
      void* mem = mmap(nullptr, entry.second, PROT_READ, MAP_SHARED, fd, 0);
      if (mem == MAP_FAILED) {
        *error = "Cannot map a camera buffer.";
        for (auto& [addr, size] : maps) {
          munmap(addr, size);
        }
        return std::nullopt;
      }
      maps.emplace_back(mem, entry.second);
      entry.first = static_cast<const uint8_t*>(mem);
    }
    auto& planes = s.planes[buffer.get()];
    for (const auto& plane : buffer->planes()) {
      planes.push_back(by_fd[plane.fd.get()].first + plane.offset);
    }
  }

  std::vector<std::unique_ptr<libcamera::Request>> requests;
  for (const auto& buffer : allocator.buffers(stream)) {
    auto request = s.camera->createRequest();
    if (!request || request->addBuffer(stream, buffer.get()) != 0) {
      *error = "Cannot make a camera request.";
      requests.clear();
      break;
    }
    // An initializer list: the control is a libcamera::Span before 0.8, a
    // std::span from then on.
    request->controls().set(libcamera::controls::FrameDurationLimits,
                            {kFrameDuration, kFrameDuration});
    requests.push_back(std::move(request));
  }

  std::optional<StillFrame> result;
  if (!requests.empty()) {
    {
      const std::lock_guard lock(s.mutex);
      s.done = false;
      s.frames = 0;
      s.settler = {};
      s.min_gain = MinGain(*s.camera);
      s.options = options;
      s.config = stream_config;
      s.frame.reset();
    }
    s.camera->requestCompleted.connect(&s, &Impl::OnRequest);
    if (const int res = s.camera->start(); res != 0) {
      *error = std::string("Cannot start the camera: ") + std::strerror(-res);
    } else {
      for (auto& request : requests) {
        s.camera->queueRequest(request.get());
      }
      std::unique_lock lock(s.mutex);
      if (!s.done_cv.wait_for(lock, kCaptureTimeout,
                              [&s] { return s.done || s.canceled; })) {
        *error = "The camera gave no picture in time.";
      } else if (!s.done) {
        *error = "The capture was canceled.";
      }
      s.done = true;  // Later requests are left alone.
      result = std::move(s.frame);
      lock.unlock();
      if (result) {
        result->rotation = rotation;
        result->full_range = full_range;
      }
      s.camera->stop();
      if (!result && error->empty()) {
        *error = "The camera gave no picture.";
      }
    }
    s.camera->requestCompleted.disconnect(&s);
  }
  requests.clear();
  s.planes.clear();
  for (auto& [addr, size] : maps) {
    munmap(addr, size);
  }
  allocator.free(stream);
  return result;
}

}  // namespace camera_plugin
