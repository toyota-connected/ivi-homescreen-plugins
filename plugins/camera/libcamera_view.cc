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

#include "libcamera_view.h"

#include <sys/mman.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#include <libcamera/version.h>

#include "libcamera_formats.h"
#include "logging/logging.h"
#include "sensor_controls.h"
#include "v4l2_controls.h"

namespace camera_plugin {

namespace {

// How long a camera may take to give its first picture.
constexpr std::chrono::seconds kStartTimeout{10};

int64_t Now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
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

struct LibcameraView::Impl {
  explicit Impl(LibcameraView* view) : view(view) {}

  struct MappedPlane {
    const uint8_t* data{};
    size_t length{};
    int fd{-1};
    uint32_t offset{};
  };

  LibcameraView* view;
  std::shared_ptr<libcamera::Camera> camera;
  bool acquired{};
  bool connected{};
  bool started{};
  std::unique_ptr<libcamera::CameraConfiguration> config;
  std::unique_ptr<libcamera::FrameBufferAllocator> allocator;
  std::vector<std::unique_ptr<libcamera::Request>> requests;
  std::vector<std::pair<void*, size_t>> maps;
  std::map<const libcamera::FrameBuffer*, std::vector<MappedPlane>> planes;
  double min_gain{1.0};
  // Empty: libcamera is not asked for a rate.
  std::optional<int64_t> frame_duration;
  std::atomic<bool> paused{false};
  SensorControls sensor;
  // Instead of |sensor|, for a USB camera.
  std::unique_ptr<DeviceControls> device;

  // Waits for the first picture, to report that none came.
  std::mutex watch_mutex;
  std::condition_variable watch_changed;
  bool watch_over{};
  std::thread watch;

  bool Map(const libcamera::FrameBuffer& buffer);
  // On libcamera's thread.
  void OnRequest(libcamera::Request* request);
  void OnDisconnected();
  // |request| is not const: its metadata() is not before 0.5.
  void Show(libcamera::Request& request, const libcamera::FrameBuffer& buffer);
  // Puts the rate and what the app set in |request|.
  void Control(libcamera::Request* request);
  void EndWatch();
};

bool LibcameraView::Impl::Map(const libcamera::FrameBuffer& buffer) {
  // A descriptor can hold several planes, and is mapped once.
  std::map<int, size_t> lengths;
  for (const auto& plane : buffer.planes()) {
    size_t& length = lengths[plane.fd.get()];
    length = std::max<size_t>(length, size_t{plane.offset} + plane.length);
  }
  std::map<int, const uint8_t*> mapped;
  for (const auto& [fd, length] : lengths) {
    void* data = mmap(nullptr, length, PROT_READ, MAP_SHARED, fd, 0);
    if (data == MAP_FAILED) {
      return false;
    }
    maps.emplace_back(data, length);
    mapped[fd] = static_cast<const uint8_t*>(data);
  }
  auto& list = planes[&buffer];
  for (const auto& plane : buffer.planes()) {
    const int fd = plane.fd.get();
    list.push_back({mapped[fd] + plane.offset, plane.length, fd, plane.offset});
  }
  return !list.empty();
}

void LibcameraView::Impl::Control(libcamera::Request* request) {
  if (frame_duration) {
    // An initializer list: the control is a libcamera::Span before 0.8, a
    // std::span from then on.
    request->controls().set(libcamera::controls::FrameDurationLimits,
                            {*frame_duration, *frame_duration});
  }
  if (!device) {
    sensor.Apply(request->controls());
  }
}

// Not const, for libcamera to call it.
// NOLINTNEXTLINE(readability-make-member-function-const)
void LibcameraView::Impl::OnDisconnected() {
  view->ReportFailed("it was unplugged");
}

void LibcameraView::Impl::OnRequest(libcamera::Request* request) {
  if (request->status() == libcamera::Request::RequestCancelled) {
    return;
  }
  const libcamera::FrameBuffer* buffer = request->buffers().begin()->second;
  if (!paused &&
      buffer->metadata().status == libcamera::FrameMetadata::FrameSuccess) {
    Show(*request, *buffer);
  }
  request->reuse(libcamera::Request::ReuseBuffers);
  Control(request);
  camera->queueRequest(request);
}

void LibcameraView::Impl::Show(libcamera::Request& request,
                               const libcamera::FrameBuffer& buffer) {
  const auto it = planes.find(&buffer);
  if (it == planes.end()) {
    return;
  }
  const std::vector<MappedPlane>& mapped = it->second;
  const auto& metadata = buffer.metadata();
  const auto used = metadata.planes();
  const auto stride = static_cast<int>(config->at(0).stride);
  const auto plane = [&](const size_t i) {
    // How much of MJPEG's buffer is the picture.
    const size_t size =
        i < used.size() && used[i].bytesused != 0
            ? std::min<size_t>(used[i].bytesused, mapped[i].length)
            : mapped[i].length;
    return Plane{mapped[i].data, size, stride};
  };
  CameraPicture picture;
  picture.first = plane(0);
  picture.dmabuf = {mapped[0].fd, mapped[0].offset};
  if (mapped.size() > 1) {
    picture.second = plane(1);
    picture.dmabuf->chroma_fd = mapped[1].fd;
    picture.dmabuf->chroma_offset = mapped[1].offset;
  }
  // V4L2's time, in CLOCK_MONOTONIC for most drivers: the time now for one
  // that counts from elsewhere.
  const int64_t now = Now();
  const auto captured = static_cast<int64_t>(metadata.timestamp);
  picture.time =
      captured > now - 1'000'000'000 && captured <= now ? captured : now;

  const auto& told = request.metadata();
  const auto time = told.get(libcamera::controls::ExposureTime);
  const auto gain = told.get(libcamera::controls::AnalogueGain);
  if (gain) {
    picture.gain = static_cast<double>(*gain) / min_gain;
  }
  if (time && gain) {
    picture.exposure = static_cast<double>(*time) * static_cast<double>(*gain);
    sensor.Told({static_cast<double>(*time), static_cast<double>(*gain)});
  }
  // AeState from 0.5 on, AeLocked before.
#if LIBCAMERA_VERSION_MAJOR == 0 && LIBCAMERA_VERSION_MINOR < 5
  if (const auto locked = told.get(libcamera::controls::AeLocked)) {
    picture.settled = *locked;
  }
#else
  if (const auto state = told.get(libcamera::controls::AeState)) {
    picture.settled = *state == libcamera::controls::AeStateConverged;
  }
#endif
  view->CameraView::Show(picture);
}

void LibcameraView::Impl::EndWatch() {
  {
    const std::lock_guard lock(watch_mutex);
    watch_over = true;
  }
  watch_changed.notify_all();
  if (watch.joinable()) {
    watch.join();
  }
  watch_over = false;
}

LibcameraView::LibcameraView(flutter::TextureRegistrar* textures,
                             std::shared_ptr<libcamera::Camera> camera,
                             std::string id,
                             const CameraMode& mode)
    : CameraView(textures, mode),
      id_(std::move(id)),
      impl_(std::make_unique<Impl>(this)) {
  impl_->camera = std::move(camera);
  if (!impl_->camera) {
    return;
  }
  for (const int fd : OpenDevices(*impl_->camera)) {
    auto device = V4l2Controls::Make(fd);
    if (device && !impl_->device) {
      impl_->device = std::make_unique<DeviceControls>(std::move(device));
    }
  }
}

CameraControls* LibcameraView::controls() const {
  if (impl_->device) {
    return impl_->device.get();
  }
  return &impl_->sensor;
}

LibcameraView::~LibcameraView() {
  LibcameraView::Stop();
}

// static
CameraMode LibcameraView::FitMode(libcamera::Camera& camera, CameraMode mode) {
  if (const auto config = Configure(camera, mode)) {
    const libcamera::Size size = config->at(0).size;
    mode.size = {size.width, size.height};
  }
  return mode;
}

bool LibcameraView::Start() {
  Stop();
  Began();
  if (const char* why = StartCamera()) {
    StopCamera();
    // Said where the other ways to fail are, so that the app gets the reason.
    ReportFailed(why);
  }
  return true;
}

const char* LibcameraView::StartCamera() {
  Impl& s = *impl_;
  if (!s.camera) {
    return "there is no camera by this name";
  }
  if (const int res = s.camera->acquire(); res != 0) {
    ihs::log::error("[LibcameraView] cannot acquire {}: {}", id_,
                    std::strerror(-res));
    return res == -EBUSY ? "it is in use" : "it cannot be opened";
  }
  s.acquired = true;
  s.config = Configure(*s.camera, mode());
  if (!s.config || s.config->at(0).size !=
                       libcamera::Size(mode().size.width, mode().size.height)) {
    return "it does not give this size";
  }
  libcamera::StreamConfiguration& stream = s.config->at(0);
  if (const int res = s.camera->configure(s.config.get()); res != 0) {
    ihs::log::error("[LibcameraView] cannot configure {}: {}", id_,
                    std::strerror(-res));
    return "it cannot be configured";
  }
  ihs::log::info("[LibcameraView] {}: {} {} at {:.2f}", id_, stream.toString(),
                 stream.colorSpace ? stream.colorSpace->toString() : "",
                 mode().rate ? mode().rate->value() : 0.0);
  s.allocator = std::make_unique<libcamera::FrameBufferAllocator>(s.camera);
  if (s.allocator->allocate(stream.stream()) < 0) {
    return "it has no buffers";
  }
  s.frame_duration.reset();
  if (mode().rate && mode().rate->value() > 0.0 &&
      s.camera->controls().count(&libcamera::controls::FrameDurationLimits) !=
          0) {
    // Without a limit, exposure in the dark can grow to over a second a frame.
    s.frame_duration = static_cast<int64_t>(1e6 / mode().rate->value());
  }
  s.min_gain = MinGain(*s.camera);
  s.sensor.Configure(s.camera->controls(), s.frame_duration);
  for (const auto& buffer : s.allocator->buffers(stream.stream())) {
    if (!s.Map(*buffer)) {
      return "its buffers cannot be read";
    }
    auto request = s.camera->createRequest();
    if (!request || request->addBuffer(stream.stream(), buffer.get()) != 0) {
      return "it takes no requests";
    }
    // In the requests: rkisp1 ignores the controls given to start().
    s.Control(request.get());
    s.requests.push_back(std::move(request));
  }
  s.camera->requestCompleted.connect(&s, &Impl::OnRequest);
  s.camera->disconnected.connect(&s, &Impl::OnDisconnected);
  s.connected = true;
  if (const int res = s.camera->start(); res != 0) {
    ihs::log::error("[LibcameraView] cannot start {}: {}", id_,
                    std::strerror(-res));
    return "it cannot be started";
  }
  s.started = true;
  for (const auto& request : s.requests) {
    s.camera->queueRequest(request.get());
  }
  s.watch = std::thread([this, &s] {
    std::unique_lock lock(s.watch_mutex);
    if (!s.watch_changed.wait_for(lock, kStartTimeout,
                                  [&s] { return s.watch_over; }) &&
        !shown() && !s.paused) {
      ReportFailed("it gave no picture");
    }
  });
  return nullptr;
}

void LibcameraView::StopCamera() {
  Impl& s = *impl_;
  s.EndWatch();
  if (s.started) {
    // Returns once every request has come back.
    s.camera->stop();
    s.started = false;
  }
  if (s.connected) {
    s.camera->requestCompleted.disconnect(&s);
    s.camera->disconnected.disconnect(&s);
    s.connected = false;
  }
  s.requests.clear();
  s.planes.clear();
  for (const auto& [data, length] : s.maps) {
    munmap(data, length);
  }
  s.maps.clear();
  s.allocator.reset();
  s.config.reset();
  if (s.acquired) {
    s.camera->release();
    s.acquired = false;
  }
}

void LibcameraView::Stop() {
  if (!impl_->acquired) {
    return;
  }
  EndPicture();
  StopCamera();
  Ended();
}

void LibcameraView::PauseStream() const {
  impl_->paused = true;
}

void LibcameraView::ResumeStream() const {
  impl_->paused = false;
}

}  // namespace camera_plugin
