/*
 * Copyright 2020-2025 Toyota Connected North America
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

#include "camera_stream.h"

#include <array>
#include <chrono>
#include <utility>

#include <spa/param/buffers.h>
#include <spa/param/format-utils.h>
#include <spa/param/format.h>
#include <spa/param/video/raw-utils.h>
#include <spa/param/video/raw.h>
#include <spa/pod/builder.h>

#include "pipewire_graph.h"
#include "plugins/common/common.h"

//------------------------------------------------------------------------------
// Constructor
//------------------------------------------------------------------------------
camera_stream::camera_stream(flutter::PluginRegistrarDesktop* plugin_registrar,
                             std::string camera_id,
                             const CameraMode& mode)
    : CameraView(plugin_registrar->texture_registrar(), mode),
      camera_id_(std::move(camera_id)) {}

//------------------------------------------------------------------------------
// Destructor
//------------------------------------------------------------------------------
camera_stream::~camera_stream() {
  Stop();
}

//------------------------------------------------------------------------------
// Give the preview texture back: its GL objects and its registration.  Only
// with the stream stopped, so that no frame is being uploaded.
//------------------------------------------------------------------------------
//------------------------------------------------------------------------------
// Start capturing from the given node ID
//------------------------------------------------------------------------------
bool camera_stream::Start(const std::string& camera_id) {
  Stop();

  // 1) Ensure the manager is running
  auto& mgr = pipewire_graph::instance();
  if (!mgr.initialize()) {
    ihs::log::error("[CameraStream] fail to initialize PipewireGraph.");
    return false;
  }

  auto* loop = mgr.threadLoop();
  if (!loop) {
    ihs::log::error("[CameraStream] threadLoop is null!");
    return false;
  }

  // 2) Lock the thread loop while creating the stream
  pw_thread_loop_lock(loop);
  {
    auto* core = mgr.core();
    if (!core) {
      ihs::log::error("[CameraStream] no valid PipeWire core.");
      pw_thread_loop_unlock(loop);
      return false;
    }

    // Create the pw_stream
    pw_properties* props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_MEDIA_ROLE, "Camera", "node.target", camera_id.c_str(),
        // This camera or none: without these the session manager shows another
        // one when this one is unplugged or is not there.
        "node.dont-reconnect", "true", "node.dont-fallback", "true", nullptr);

    pw_stream_ = pw_stream_new(core, "MyCameraStream", props);
    if (!pw_stream_) {
      ihs::log::error("[CameraStream] failed to create pw_stream.");
      pw_thread_loop_unlock(loop);
      return false;
    }

    Began();

    // Set up the stream events
    static pw_stream_events streamEvents{};
    streamEvents.version = PW_VERSION_STREAM_EVENTS;
    streamEvents.state_changed = OnStreamStateChanged;
    streamEvents.param_changed = OnStreamParamChanged;
    streamEvents.process = OnStreamProcess;

    pw_stream_add_listener(pw_stream_, &stream_listener_, &streamEvents, this);

    // The one mode that was chosen from what the camera offers.
    std::array<uint8_t, 1024> pod_buffer{};
    spa_pod_builder builder{};
    spa_pod_builder_init(&builder, pod_buffer.data(),
                         static_cast<uint32_t>(pod_buffer.size()));
    const spa_rectangle size = {mode().size.width, mode().size.height};
    spa_pod_frame frame{};
    spa_pod_builder_push_object(&builder, &frame, SPA_TYPE_OBJECT_Format,
                                SPA_PARAM_EnumFormat);
    spa_pod_builder_add(&builder, SPA_FORMAT_mediaType,
                        SPA_POD_Id(SPA_MEDIA_TYPE_video), 0);
    if (mode().format == CameraFormat::kMjpeg) {
      spa_pod_builder_add(&builder, SPA_FORMAT_mediaSubtype,
                          SPA_POD_Id(SPA_MEDIA_SUBTYPE_mjpg), 0);
    } else {
      spa_pod_builder_add(&builder, SPA_FORMAT_mediaSubtype,
                          SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                          SPA_FORMAT_VIDEO_format,
                          SPA_POD_Id(mode().format == CameraFormat::kNv12
                                         ? SPA_VIDEO_FORMAT_NV12
                                         : SPA_VIDEO_FORMAT_YUY2),
                          0);
    }
    spa_pod_builder_add(&builder, SPA_FORMAT_VIDEO_size,
                        SPA_POD_Rectangle(&size), 0);
    if (mode().rate) {
      const spa_fraction rate = {mode().rate->num, mode().rate->denom};
      spa_pod_builder_add(&builder, SPA_FORMAT_VIDEO_framerate,
                          SPA_POD_Fraction(&rate), 0);
    }
    const spa_pod* params[1] = {
        static_cast<const spa_pod*>(spa_pod_builder_pop(&builder, &frame))};
    ihs::log::info("[CameraStream] camera {}: {} {}x{} at {:.2f}", camera_id,
                   CameraFormatName(mode().format), camera_width(),
                   camera_height(), mode().rate ? mode().rate->value() : 0.0);

    // Actually connect the stream
    ihs::log::debug("[CameraStream] connecting to camera_id: {}", camera_id);
    if (int res = pw_stream_connect(
            pw_stream_, PW_DIRECTION_INPUT, PW_ID_ANY,
            static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                         PW_STREAM_FLAG_MAP_BUFFERS),
            params, 1);
        res < 0) {
      ihs::log::error("[CameraStream] pw_stream_connect() error: {}", res);
      spa_hook_remove(&stream_listener_);
      pw_stream_destroy(pw_stream_);
      pw_stream_ = nullptr;
      pw_thread_loop_unlock(loop);
      return false;
    }

    auto* timers = pw_thread_loop_get_loop(loop);
    start_timer_ = pw_loop_add_timer(timers, OnStartTimeout, this);
    if (start_timer_) {
      timespec timeout{kStartTimeoutSeconds, 0};
      pw_loop_update_timer(timers, start_timer_, &timeout, nullptr, false);
    }
  }
  pw_thread_loop_unlock(loop);

  return true;
}

//------------------------------------------------------------------------------
// Stop capturing
//------------------------------------------------------------------------------
void camera_stream::Stop() {
  EndPicture();
  if (!pw_stream_) {
    return;  // already stopped
  }

  auto& mgr = pipewire_graph::instance();
  auto* loop = mgr.threadLoop();

  // Lock while destroying
  pw_thread_loop_lock(loop);
  {
    if (start_timer_) {
      pw_loop_destroy_source(pw_thread_loop_get_loop(loop), start_timer_);
      start_timer_ = nullptr;
    }
    // First, or the end of the stream is reported as a failure.
    spa_hook_remove(&stream_listener_);
    pw_stream_destroy(pw_stream_);
    pw_stream_ = nullptr;
  }
  pw_thread_loop_unlock(loop);
  Ended();
}
//------------------------------------------------------------------------------
// Private method: called each time there's a new MJPEG frame
//------------------------------------------------------------------------------
int64_t camera_stream::FrameTime() {
  // Cameras take longer than this only when something is wrong.
  constexpr int64_t kLate = SPA_NSEC_PER_SEC;
  const int64_t now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                          std::chrono::steady_clock::now().time_since_epoch())
                          .count();
  int64_t time = now;
  if (pw_time cycle{};
      pw_stream_get_time_n(pw_stream_, &cycle, sizeof(cycle)) == 0 &&
      cycle.now > cycle_time_ && cycle.now <= now && cycle.now > now - kLate) {
    // Not every source that drives its own cycles tells their time.
    time = cycle.now;
    cycle_time_ = cycle.now;
  }
  return time;
}

void camera_stream::HandleProcess() {
  if (!pw_stream_)
    return;
  pw_buffer* buf = pw_stream_dequeue_buffer(pw_stream_);
  if (!buf)
    return;

  const spa_buffer* spa_buf = buf->buffer;
  if (!spa_buf || spa_buf->n_datas < 1 || !spa_buf->datas[0].data ||
      !spa_buf->datas[0].chunk) {
    pw_stream_queue_buffer(pw_stream_, buf);
    return;
  }
  const spa_data& first = spa_buf->datas[0];
  if (first.type != data_type_) {
    data_type_ = first.type;
    ihs::log::debug("[CameraStream] frames come in {}",
                    data_type_ == SPA_DATA_DmaBuf  ? "dma-bufs"
                    : data_type_ == SPA_DATA_MemFd ? "memfds"
                                                   : "memory");
  }
  const auto plane = [](const spa_data& d) {
    return camera_plugin::Plane{
        static_cast<const uint8_t*>(d.data) + d.chunk->offset, d.chunk->size,
        d.chunk->stride};
  };
  camera_plugin::CameraPicture picture;
  picture.first = plane(first);
  // NV12 comes in one plane after the Y rows, as V4L2 gives it, or in a second.
  const spa_data* second = spa_buf->n_datas >= 2 &&
                                   spa_buf->datas[1].data != nullptr &&
                                   spa_buf->datas[1].chunk != nullptr
                               ? &spa_buf->datas[1]
                               : nullptr;
  if (second) {
    picture.second = plane(*second);
  }
  if (first.type == SPA_DATA_DmaBuf) {
    // The mapping's offset, and the chunk's in it.
    picture.dmabuf = {static_cast<int>(first.fd),
                      first.mapoffset + first.chunk->offset};
    if (second && second->type == SPA_DATA_DmaBuf) {
      picture.dmabuf->chroma_fd = static_cast<int>(second->fd);
      picture.dmabuf->chroma_offset = second->mapoffset + second->chunk->offset;
    }
  }
  picture.time = FrameTime();
  Show(picture);
  pw_stream_queue_buffer(pw_stream_, buf);
}

//------------------------------------------------------------------------------
// Static callback proxies
//------------------------------------------------------------------------------
const char* StreamStateToString(const pw_stream_state state) {
  switch (state) {
    case PW_STREAM_STATE_ERROR:
      return "PW_STREAM_STATE_ERROR";
    case PW_STREAM_STATE_UNCONNECTED:
      return "PW_STREAM_STATE_UNCONNECTED";
    case PW_STREAM_STATE_CONNECTING:
      return "PW_STREAM_STATE_CONNECTING";
    case PW_STREAM_STATE_PAUSED:
      return "PW_STREAM_STATE_PAUSED";
    case PW_STREAM_STATE_STREAMING:
      return "PW_STREAM_STATE_STREAMING";
    default:
      return "PW_STREAM_STATE_UNKNOWN";
  }
}

void camera_stream::OnStartTimeout(void* data, uint64_t /* expirations */) {
  if (auto* self = static_cast<camera_stream*>(data); !self->shown()) {
    self->ReportFailed("no picture from the camera");
  }
}

void camera_stream::OnStreamStateChanged(void* data,
                                         const pw_stream_state old_state,
                                         const pw_stream_state new_state,
                                         const char* error) {
  if (new_state == PW_STREAM_STATE_ERROR) {
    // Without this the preview stays empty and nothing says why.
    ihs::log::error("[CameraStream] stream error: {}",
                    error != nullptr ? error : "(no message)");
  }
  ihs::log::debug("[CameraStream] stream state changed from {} to {}",
                  StreamStateToString(old_state),
                  StreamStateToString(new_state));
  // Not from Stop(), which takes the listener away first.
  if (new_state == PW_STREAM_STATE_ERROR ||
      new_state == PW_STREAM_STATE_UNCONNECTED) {
    static_cast<camera_stream*>(data)->ReportFailed(
        error != nullptr ? error : "the stream ended");
  }
}

// The format is settled: say which buffers the stream takes.  PipeWire waits
// for this answer before it hands buffers over, and without one it fails the
// stream ("error use input buffers").  The frames are read through a pointer
// (PW_STREAM_FLAG_MAP_BUFFERS), so memory that can be mapped is asked for.  A
// dma-buf is mapped as well: pictures and the image stream read it.
void camera_stream::OnStreamParamChanged(void* data,
                                         const uint32_t id,
                                         const spa_pod* param) {
  auto* self = static_cast<camera_stream*>(data);
  if (param == nullptr || id != SPA_PARAM_Format ||
      self->pw_stream_ == nullptr) {
    return;
  }
  std::array<uint8_t, 256> pod_buffer{};
  spa_pod_builder builder{};
  spa_pod_builder_init(&builder, pod_buffer.data(),
                       static_cast<uint32_t>(pod_buffer.size()));
  const spa_pod* params[1];
  int types = (1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr);
  if (self->takes_dmabufs()) {
    types |= 1 << SPA_DATA_DmaBuf;
  }
  params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
      SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(types)));
  if (const int res = pw_stream_update_params(self->pw_stream_, params, 1);
      res < 0) {
    ihs::log::error("[CameraStream] pw_stream_update_params() error: {}", res);
  }
}

void camera_stream::OnStreamProcess(void* data) {
  auto* self = static_cast<camera_stream*>(data);
  (void)self;
  self->HandleProcess();
}

void camera_stream::PauseStream() const {
  if (!pw_stream_)
    return;

  auto& mgr = pipewire_graph::instance();
  if (!mgr.initialize()) {
    ihs::log::error("[CameraStream] failed to initialize PipewireGraph.");
    return;
  }

  auto* loop = mgr.threadLoop();
  if (!loop) {
    ihs::log::error("[CameraStream] threadLoop is null!");
    return;
  }

  pw_thread_loop_lock(loop);
  { pw_stream_set_active(pw_stream_, false); }
  pw_thread_loop_unlock(loop);
}

void camera_stream::ResumeStream() const {
  if (!pw_stream_)
    return;

  auto& mgr = pipewire_graph::instance();
  if (!mgr.initialize()) {
    ihs::log::error("[CameraStream] failed to initialize PipewireGraph.");
    return;
  }

  auto* loop = mgr.threadLoop();
  if (!loop) {
    ihs::log::error("[CameraStream] threadLoop is null!");
    return;
  }

  pw_thread_loop_lock(loop);
  { pw_stream_set_active(pw_stream_, true); }
  pw_thread_loop_unlock(loop);
}
