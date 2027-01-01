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

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <future>
#include <memory>
#include <optional>
#include <sstream>
#include <utility>
#include <vector>

#include <GLES2/gl2.h>
#include <jpeglib.h>
#include <spa/param/buffers.h>
#include <spa/param/format-utils.h>
#include <spa/param/format.h>
#include <spa/param/video/raw-utils.h>
#include <spa/param/video/raw.h>
#include <spa/pod/builder.h>

#include "camera/i420.h"
#include "camera/nv12.h"
#include "camera/picture_rgb.h"
#include "gl/shell_egl.h"
#include "glib/user_files.h"
#include "pipewire_graph.h"
#include "plugins/common/common.h"

static constexpr char kPictureCaptureExtension[] = "jpeg";

// libjpeg's own error_exit calls exit(), so a corrupt camera frame or a failed
// write would end the whole shell.  This one jumps back to the caller, which
// keeps no C++ objects alive across the jump.
struct JpegError {
  jpeg_error_mgr mgr;
  jmp_buf jump;
  char message[JMSG_LENGTH_MAX];
};

[[noreturn]] static void jpeg_error_exit(j_common_ptr cinfo) {
  auto* error = reinterpret_cast<JpegError*>(cinfo->err);
  (*cinfo->err->format_message)(cinfo, error->message);
  // libjpeg's documented recovery; a C++ throw would have to unwind through
  // libjpeg's C frames.
  longjmp(error->jump, 1);  // NOLINT(cert-err52-cpp)
}

//------------------------------------------------------------------------------
// A helper function for MJPEG decoding
//------------------------------------------------------------------------------
static int decode_mjpeg(const uint8_t* input,
                        size_t input_size,
                        uint8_t* output,
                        int out_width,
                        int out_height) {
  jpeg_decompress_struct cinfo{};
  JpegError error{};
  cinfo.err = jpeg_std_error(&error.mgr);
  error.mgr.error_exit = jpeg_error_exit;
  if (setjmp(error.jump)) {  // NOLINT(cert-err52-cpp)
    ihs::log::error("[decode_mjpeg] {}", error.message);
    jpeg_destroy_decompress(&cinfo);
    return -1;
  }
  jpeg_create_decompress(&cinfo);

  jpeg_mem_src(&cinfo, input, input_size);
  if (jpeg_read_header(&cinfo, TRUE) != JPEG_HEADER_OK) {
    ihs::log::error("[decode_mjpeg] failed to read JPEG header.");
    jpeg_destroy_decompress(&cinfo);
    return -1;
  }

  jpeg_start_decompress(&cinfo);
  if (static_cast<int>(cinfo.output_width) != out_width ||
      static_cast<int>(cinfo.output_height) != out_height ||
      cinfo.output_components != 3) {
    ihs::log::error("[decode_mjpeg] unexpected size.");
    // Not jpeg_finish_decompress: with scanlines unread that is an error.
    jpeg_abort_decompress(&cinfo);
    jpeg_destroy_decompress(&cinfo);
    return -1;
  }

  const unsigned long long row_stride =
      cinfo.output_width * cinfo.output_components;
  while (cinfo.output_scanline < cinfo.output_height) {
    JSAMPROW row[1];
    row[0] = &output[cinfo.output_scanline * row_stride];
    jpeg_read_scanlines(&cinfo, row, 1);
  }

  jpeg_finish_decompress(&cinfo);
  jpeg_destroy_decompress(&cinfo);
  return 0;
}

// Whether a YUY2 picture of |width|x|height| with rows |stride| apart fits in
// |input_size| bytes.
static bool yuy2_fits(const size_t input_size,
                      const int stride,
                      const int width,
                      const int height) {
  const size_t row = static_cast<size_t>(width) * 2;
  // The last row need not be padded.
  if (const size_t expected_size =
          static_cast<size_t>(stride) * (height - 1) + row;
      stride < static_cast<int>(row) || input_size < expected_size) {
    ihs::log::error("[yuy2_fits] {} bytes, {} a row, for {}x{}", input_size,
                    stride, width, height);
    return false;
  }
  return true;
}

// Copies the rows of a YUY2 picture without the padding at their ends.
static int copy_yuy2(const uint8_t* input,
                     size_t input_size,
                     uint8_t* output,
                     const int stride,
                     const int width,
                     const int height) {
  if (!yuy2_fits(input_size, stride, width, height)) {
    return -1;
  }
  const size_t row = static_cast<size_t>(width) * 2;
  if (static_cast<size_t>(stride) == row) {
    std::memcpy(output, input, row * height);
    return 0;
  }
  for (int y = 0; y < height; ++y) {
    std::memcpy(output + row * y, input + static_cast<size_t>(stride) * y, row);
  }
  return 0;
}

//------------------------------------------------------------------------------
// Constructor
//------------------------------------------------------------------------------
camera_stream::camera_stream(flutter::PluginRegistrarDesktop* plugin_registrar,
                             std::string camera_id,
                             const CameraMode& mode)
    : registrar_(plugin_registrar),
      mode_(mode),
      width_(static_cast<int>(mode.size.width)),
      height_(static_cast<int>(mode.size.height)),
      preview_gl_(mode.format,
                  static_cast<int>(mode.size.width),
                  static_cast<int>(mode.size.height)),
      camera_id_(std::move(camera_id)) {
  // A picture as it is kept: YUY2, NV12 without padding, or RGB from MJPEG.
  const size_t bytes = mode_.format == CameraFormat::kNv12
                           ? camera_plugin::Nv12Bytes(width_, height_)
                           : static_cast<size_t>(width_) * height_ *
                                 (mode_.format == CameraFormat::kYuy2 ? 2 : 3);
  decoded_buffer_ = std::make_unique<uint8_t[]>(bytes);
  next_buffer_ = std::make_unique<uint8_t[]>(bytes);

  // A Vulkan backend has no GL: the preview is VkImages there.
  vk_preview_ = camera_plugin::VkPreview::Create(
      mode_.format, static_cast<uint32_t>(width_),
      static_cast<uint32_t>(height_));
  if (vk_preview_) {
    RegisterVulkanTexture();
    return;
  }

  gl_ = std::make_unique<plugin_common::GlContext>(
      registrar_->texture_registrar(), plugin_common::ShellEglFromShell(),
      "CAMERA_SHARED_CONTEXT");
  if (gl_->own()) {
    ihs::log::info("[CameraStream] GL context: its own");
  } else {
    ihs::log::info("[CameraStream] GL context: the shell's ({})",
                   gl_->shared_reason());
  }
  std::optional<plugin_common::GlContext::Scope> context(std::in_place, *gl_);
  if (!context->current()) {
    // The texture would be registered with nothing to show.
    ihs::log::error("[CameraStream] no GL context to make the preview in");
    context.reset();
    gl_->Destroy();
    return;
  }

  glGenFramebuffers(1, &framebuffer_);
  glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);

  glGenTextures(1, &gl_texture_);

  glBindTexture(GL_TEXTURE_2D, gl_texture_);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width_, height_, 0, GL_RGBA,
               GL_UNSIGNED_BYTE, nullptr);
  glBindTexture(GL_TEXTURE_2D, 0);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                         gl_texture_, 0);

  if (auto status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
      status != GL_FRAMEBUFFER_COMPLETE) {
    ihs::log::error("[camera_plugin] framebufferStatus: 0x{:X}", status);
  } else {
    // Black until the first picture.
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
  }

  // YUY2 and NV12 can be drawn from the camera's buffers, where the shell's
  // EGL can import them.  CAMERA_DMABUF=0 copies them instead.
  if (mode_.format != CameraFormat::kMjpeg && PreviewGl::CanImport()) {
    const char* dmabuf = std::getenv("CAMERA_DMABUF");
    dmabuf_ = dmabuf == nullptr || std::strcmp(dmabuf, "0") != 0;
  }
  ihs::log::debug("[CameraStream] dma-buf import: {}", dmabuf_.load());

  glFinish();
  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  context.reset();

  descriptor = {
      .struct_size = sizeof(FlutterDesktopGpuSurfaceDescriptor),
      .handle = &gl_texture_,
      .width = static_cast<size_t>(width_),
      .height = static_cast<size_t>(height_),
      .visible_width = static_cast<size_t>(width_),
      .visible_height = static_cast<size_t>(height_),
      .format = kFlutterDesktopPixelFormatRGBA8888,
      .release_callback = [](void* /* release_context */) {},
      .release_context = this,
  };

  gpu_surface_texture = std::make_unique<flutter::GpuSurfaceTexture>(
      kFlutterDesktopGpuSurfaceTypeGlTexture2D,
      [&](size_t /* width */, size_t /* height */)
          -> const FlutterDesktopGpuSurfaceDescriptor* { return &descriptor; });

  // A member: the registrar keeps a pointer into the variant.
  texture_variant_ =
      std::make_unique<flutter::TextureVariant>(*gpu_surface_texture);
  // The id is the one the registrar returns.  It is not the GL name, which
  // the driver hands out again once a texture is deleted.
  texture_id_ =
      registrar_->texture_registrar()->RegisterTexture(texture_variant_.get());
  if (texture_id_ < 0) {
    ihs::log::error("[camera_plugin] texture registration failed");
    ReleaseTexture();
    return;
  }
  registrar_->texture_registrar()->MarkTextureFrameAvailable(texture_id_);
}

void camera_stream::RegisterVulkanTexture() {
  // The callback runs on the raster thread, for each frame the engine draws.
  texture_variant_ =
      std::make_shared<flutter::TextureVariant>(flutter::GpuSurfaceTexture(
          kFlutterDesktopGpuSurfaceTypeVkImage,
          [preview = vk_preview_.get()](size_t /* width */, size_t /* height */)
              -> const FlutterDesktopGpuSurfaceDescriptor* {
            return preview->Acquire();
          }));
  texture_id_ =
      registrar_->texture_registrar()->RegisterTexture(texture_variant_.get());
  if (texture_id_ < 0) {
    ihs::log::error("[camera_plugin] Vulkan texture registration failed");
    vk_preview_.reset();
    texture_variant_.reset();
    return;
  }
  // Nothing to mark until the first picture: Acquire has no image before it.
  // The camera's dma-bufs are read by the shader where the device can import
  // them.  CAMERA_DMABUF=0 copies them instead (VkPreview::CanImport).
  dmabuf_ = vk_preview_->CanImport();
  ihs::log::debug("[CameraStream] dma-buf import: {}", dmabuf_.load());
}

//------------------------------------------------------------------------------
// Destructor
//------------------------------------------------------------------------------
camera_stream::~camera_stream() {
  Stop();
  ReleaseTexture();
}

//------------------------------------------------------------------------------
// Give the preview texture back: its GL objects and its registration.  Only
// with the stream stopped, so that no frame is being uploaded.
//------------------------------------------------------------------------------
void camera_stream::ReleaseTexture() {
  std::lock_guard lock(frame_mutex_);
  auto* textures = registrar_->texture_registrar();
  if (gl_texture_ != 0 || framebuffer_ != 0) {
    // Without a context (the shell is shutting down) the objects go with it.
    if (const plugin_common::GlContext::Scope context(*gl_);
        context.current()) {
      preview_gl_.Release();
      glDeleteFramebuffers(1, &framebuffer_);
      glDeleteTextures(1, &gl_texture_);
    }
    framebuffer_ = 0;
    gl_texture_ = 0;
  }
  if (gl_) {
    // After everything made in it.
    gl_->Destroy();
  }
  if (texture_id_ >= 0 && vk_preview_) {
    // The engine may still be sampling an image.  The completion runs once it
    // has released every one, and owns the images and the variant until then.
    textures->UnregisterTexture(
        texture_id_, [preview = std::move(vk_preview_),
                      texture = std::move(texture_variant_)]() mutable {
          preview.reset();
          texture.reset();
        });
    texture_id_ = -1;
  } else if (texture_id_ >= 0) {
    textures->UnregisterTexture(texture_id_);
    texture_id_ = -1;
  }
}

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

    ++run_;
    shown_ = false;
    failed_ = false;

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
    const spa_rectangle size = {mode_.size.width, mode_.size.height};
    spa_pod_frame frame{};
    spa_pod_builder_push_object(&builder, &frame, SPA_TYPE_OBJECT_Format,
                                SPA_PARAM_EnumFormat);
    spa_pod_builder_add(&builder, SPA_FORMAT_mediaType,
                        SPA_POD_Id(SPA_MEDIA_TYPE_video), 0);
    if (mode_.format == CameraFormat::kMjpeg) {
      spa_pod_builder_add(&builder, SPA_FORMAT_mediaSubtype,
                          SPA_POD_Id(SPA_MEDIA_SUBTYPE_mjpg), 0);
    } else {
      spa_pod_builder_add(&builder, SPA_FORMAT_mediaSubtype,
                          SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
                          SPA_FORMAT_VIDEO_format,
                          SPA_POD_Id(mode_.format == CameraFormat::kNv12
                                         ? SPA_VIDEO_FORMAT_NV12
                                         : SPA_VIDEO_FORMAT_YUY2),
                          0);
    }
    spa_pod_builder_add(&builder, SPA_FORMAT_VIDEO_size,
                        SPA_POD_Rectangle(&size), 0);
    if (mode_.rate) {
      const spa_fraction rate = {mode_.rate->num, mode_.rate->denom};
      spa_pod_builder_add(&builder, SPA_FORMAT_VIDEO_framerate,
                          SPA_POD_Fraction(&rate), 0);
    }
    const spa_pod* params[1] = {
        static_cast<const spa_pod*>(spa_pod_builder_pop(&builder, &frame))};
    ihs::log::info("[CameraStream] camera {}: {} {}x{} at {:.2f}", camera_id,
                   CameraFormatName(mode_.format), width_, height_,
                   mode_.rate ? mode_.rate->value() : 0.0);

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
    shown_ = false;
  }
  pw_thread_loop_unlock(loop);
  {
    // The stream gave its buffers back; a picture waited for will not come.
    std::lock_guard lock(frame_mutex_);
    if (vk_preview_) {
      vk_preview_->ForgetImports();
    }
    kept_changed_.notify_all();
  }
}

// Writes |image_data|, |width| x |height| RGB, to |file| as a JPEG.
// Returns false, after logging, on any libjpeg error, a failed write included.
static bool write_jpeg(FILE* file,
                       const unsigned char* image_data,
                       const int width,
                       const int height,
                       const int quality) {
  jpeg_compress_struct cinfo{};
  JpegError error{};
  cinfo.err = jpeg_std_error(&error.mgr);
  error.mgr.error_exit = jpeg_error_exit;
  if (setjmp(error.jump)) {  // NOLINT(cert-err52-cpp)
    ihs::log::error("[camera_stream] JPEG write failed: {}", error.message);
    jpeg_destroy_compress(&cinfo);
    return false;
  }
  jpeg_create_compress(&cinfo);
  jpeg_stdio_dest(&cinfo, file);

  cinfo.image_width = width;
  cinfo.image_height = height;
  cinfo.input_components = 3;
  cinfo.in_color_space = JCS_RGB;
  jpeg_set_defaults(&cinfo);
  jpeg_set_quality(&cinfo, quality, TRUE);

  jpeg_start_compress(&cinfo, TRUE);
  while (cinfo.next_scanline < cinfo.image_height) {
    auto row = const_cast<JSAMPROW>(
        &image_data[static_cast<size_t>(cinfo.next_scanline) * width * 3]);
    jpeg_write_scanlines(&cinfo, &row, 1);
  }
  // Flushes the file and fails, through error_exit, if the write did.
  jpeg_finish_compress(&cinfo);
  jpeg_destroy_compress(&cinfo);
  return true;
}

static void YUY2ToI420Planes(const uint8_t* src,
                             int src_stride,
                             int width,
                             int height,
                             uint8_t* dst_y,
                             int y_stride,
                             uint8_t* dst_u,
                             int u_stride,
                             uint8_t* dst_v,
                             int v_stride) {
  // Each pair of rows is copied before it is converted: a camera's buffer may
  // be memory that is not cached, where reading single bytes is slow.
  const size_t row_bytes = (static_cast<size_t>(width) + 1) / 2 * 4;
  const size_t readable = std::min(row_bytes, static_cast<size_t>(src_stride));
  std::vector<uint8_t> rows(row_bytes * 2);
  // Process 2 rows at a time (because I420 is 4:2:0)
  for (int j = 0; j < height; j += 2) {
    std::memcpy(rows.data(), src + static_cast<ptrdiff_t>(j) * src_stride,
                readable);
    const uint8_t* row0 = rows.data();
    const uint8_t* row1 = row0;
    if (j + 1 < height) {
      std::memcpy(rows.data() + row_bytes,
                  src + static_cast<ptrdiff_t>(j + 1) * src_stride, readable);
      row1 = rows.data() + row_bytes;
    }

    uint8_t* y0 = dst_y + j * y_stride;
    uint8_t* y1 = dst_y + (j + 1) * y_stride;

    uint8_t* urow = dst_u + (j / 2) * u_stride;
    uint8_t* vrow = dst_v + (j / 2) * v_stride;

    for (int i = 0; i < width; i += 2) {
      // Packed bytes for two pixels on row0: Y00 U0 Y01 V0
      const int off0 = i * 2;  // 2 bytes per pixel
      uint8_t Y00 = row0[off0 + 0];
      uint8_t U0 = row0[off0 + 1];
      uint8_t Y01 = row0[off0 + 2];
      uint8_t V0 = row0[off0 + 3];

      // Packed bytes for two pixels on row1: Y10 U1 Y11 V1
      const int off1 = i * 2;
      uint8_t Y10 = row1[off1 + 0];
      uint8_t U1 = row1[off1 + 1];
      uint8_t Y11 = row1[off1 + 2];
      uint8_t V1 = row1[off1 + 3];

      // Write Y plane (full resolution)
      y0[i + 0] = Y00;
      y0[i + 1] = Y01;
      y1[i + 0] = Y10;
      y1[i + 1] = Y11;

      // Subsample U/V: average over 2x2 block (two rows)
      urow[i / 2] = static_cast<uint8_t>(
          (static_cast<int>(U0) + static_cast<int>(U1)) / 2);
      vrow[i / 2] = static_cast<uint8_t>(
          (static_cast<int>(V0) + static_cast<int>(V1)) / 2);
    }
  }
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

  if (!buf->buffer->datas[0].data) {
    pw_stream_queue_buffer(pw_stream_, buf);
    return;
  }

  const auto* compressedData =
      static_cast<uint8_t*>(buf->buffer->datas[0].data);
  const size_t compressedSize = buf->buffer->datas[0].chunk->size;

  struct spa_buffer* spa_buf = buf->buffer;
  if (!spa_buf || spa_buf->n_datas < 1 || !spa_buf->datas[0].data) {
    pw_stream_queue_buffer(pw_stream_, buf);
    return;
  }
  if (spa_buf->datas[0].type != data_type_) {
    data_type_ = spa_buf->datas[0].type;
    ihs::log::debug("[CameraStream] frames come in {}",
                    data_type_ == SPA_DATA_DmaBuf  ? "dma-bufs"
                    : data_type_ == SPA_DATA_MemFd ? "memfds"
                                                   : "memory");
  }
  const auto* in_ptr = static_cast<const uint8_t*>(spa_buf->datas[0].data);
  const int in_stride =
      (spa_buf->datas[0].chunk && spa_buf->datas[0].chunk->stride)
          ? spa_buf->datas[0].chunk->stride
          : (width_ * 2);  // YUY2 is 2 bytes per pixel

  // Drawn from the camera's buffer, with no copy: a picture is read back from
  // the preview.
  // NV12's second plane, if it has one, is a dma-buf as well.
  const bool from_dmabuf =
      mode_.format != CameraFormat::kMjpeg &&
      spa_buf->datas[0].type == SPA_DATA_DmaBuf && dmabuf_ &&
      (mode_.format == CameraFormat::kYuy2 || spa_buf->n_datas < 2 ||
       spa_buf->datas[1].type == SPA_DATA_DmaBuf);
  const int64_t frame_time = FrameTime();
  // NV12's planes, as mapped.
  std::optional<camera_plugin::Nv12Picture> nv12;
  int ret = -1;
  if (mode_.format == CameraFormat::kYuy2) {
    ret = from_dmabuf
              ? (yuy2_fits(compressedSize, in_stride, width_, height_) ? 0 : -1)
              : copy_yuy2(compressedData, compressedSize, next_buffer_.get(),
                          in_stride, width_, height_);

    if (ret == 0 && on_image_frame && wants_image_frames &&
        wants_image_frames()) {
      I420Frame frame;
      frame.width = width_;
      frame.height = height_;
      frame.y_stride = width_;
      frame.u_stride = (width_ + 1) / 2;
      frame.v_stride = frame.u_stride;
      // An odd last row is converted as a pair.
      const size_t rows = (static_cast<size_t>(height_) + 1) / 2;
      frame.y.resize(static_cast<size_t>(frame.y_stride) * rows * 2);
      frame.u.resize(static_cast<size_t>(frame.u_stride) * rows);
      frame.v.resize(static_cast<size_t>(frame.v_stride) * rows);
      YUY2ToI420Planes(in_ptr, in_stride, width_, height_, frame.y.data(),
                       frame.y_stride, frame.u.data(), frame.u_stride,
                       frame.v.data(), frame.v_stride);
      // The pair's second row is not part of the picture.
      frame.y.resize(static_cast<size_t>(frame.y_stride) * height_);
      frame.time = frame_time;
      on_image_frame(std::move(frame));
    }
  } else if (mode_.format == CameraFormat::kNv12) {
    // In one plane after the Y rows, as V4L2 gives it, or in a second.
    const spa_data& first = spa_buf->datas[0];
    std::optional<camera_plugin::Plane> second;
    if (spa_buf->n_datas >= 2 && spa_buf->datas[1].data != nullptr &&
        spa_buf->datas[1].chunk != nullptr) {
      const spa_data& d = spa_buf->datas[1];
      second = camera_plugin::Plane{
          static_cast<const uint8_t*>(d.data) + d.chunk->offset, d.chunk->size,
          d.chunk->stride};
    }
    nv12 = camera_plugin::FindNv12Planes(
        {compressedData + (first.chunk != nullptr ? first.chunk->offset : 0),
         compressedSize, first.chunk != nullptr ? first.chunk->stride : 0},
        second, width_, height_);
    if (!nv12) {
      ihs::log::error(
          "[CameraStream] an NV12 picture of {} bytes, {} a row, "
          "is too small for {}x{}",
          compressedSize, first.chunk != nullptr ? first.chunk->stride : 0,
          width_, height_);
    } else {
      if (!from_dmabuf) {
        camera_plugin::CopyNv12(*nv12, width_, height_, next_buffer_.get());
      }
      ret = 0;
      if (on_image_frame && wants_image_frames && wants_image_frames()) {
        I420Frame frame;
        frame.width = width_;
        frame.height = height_;
        frame.y_stride = width_;
        frame.u_stride = (width_ + 1) / 2;
        frame.v_stride = frame.u_stride;
        const size_t chroma_rows = (static_cast<size_t>(height_) + 1) / 2;
        frame.y.resize(static_cast<size_t>(frame.y_stride) * height_);
        frame.u.resize(static_cast<size_t>(frame.u_stride) * chroma_rows);
        frame.v.resize(static_cast<size_t>(frame.v_stride) * chroma_rows);
        camera_plugin::Nv12ToI420(
            *nv12, width_, height_, frame.y.data(), frame.y_stride,
            frame.u.data(), frame.u_stride, frame.v.data(), frame.v_stride);
        frame.time = frame_time;
        on_image_frame(std::move(frame));
      }
    }
  } else {
    ret = decode_mjpeg(compressedData, compressedSize, next_buffer_.get(),
                       width_, height_);
    if (ret == 0 && on_image_frame && wants_image_frames &&
        wants_image_frames()) {
      I420Frame frame;
      frame.width = width_;
      frame.height = height_;
      frame.y_stride = width_;
      frame.u_stride = (width_ + 1) / 2;
      frame.v_stride = frame.u_stride;
      const size_t chroma_rows = (static_cast<size_t>(height_) + 1) / 2;
      frame.y.resize(static_cast<size_t>(frame.y_stride) * height_);
      frame.u.resize(static_cast<size_t>(frame.u_stride) * chroma_rows);
      frame.v.resize(static_cast<size_t>(frame.v_stride) * chroma_rows);
      camera_plugin::RgbToI420(next_buffer_.get(), width_ * 3, width_, height_,
                               frame.y.data(), frame.y_stride, frame.u.data(),
                               frame.u_stride, frame.v.data(), frame.v_stride);
      frame.time = frame_time;
      on_image_frame(std::move(frame));
    }
  }

  if (ret == 0) {
    bool drawn = false;
    // The GL objects cannot be made: no picture will be shown.
    bool broken = false;
    {
      std::lock_guard lock(frame_mutex_);
      if (!from_dmabuf) {
        decoded_buffer_.swap(next_buffer_);
      }
      new_frame_available_ = true;
      auto* textures = registrar_->texture_registrar();
      // Where the picture is in the camera's dma-buf: the mapping's offset,
      // and the chunk's in it.
      const auto dmabuf_picture = [&] {
        const spa_data& data = spa_buf->datas[0];
        const uint32_t offset =
            data.mapoffset + (data.chunk != nullptr ? data.chunk->offset : 0);
        PreviewGl::DmaBuf picture{static_cast<int>(data.fd), offset, in_stride};
        if (nv12) {
          picture.stride = nv12->y.stride;
          if (spa_buf->n_datas >= 2 && spa_buf->datas[1].chunk != nullptr) {
            const spa_data& uv = spa_buf->datas[1];
            picture.chroma_fd = static_cast<int>(uv.fd);
            picture.chroma_offset = uv.mapoffset + uv.chunk->offset;
          } else {
            // After the Y rows, in the same buffer.
            picture.chroma_fd = picture.fd;
            picture.chroma_offset =
                offset + static_cast<uint32_t>(nv12->uv.data - nv12->y.data);
          }
          picture.chroma_stride = nv12->uv.stride;
        }
        return picture;
      };
      // The picture in the dma-buf copied to |decoded_buffer_|, as mapped.
      const auto copy_dmabuf = [&] {
        if (nv12) {
          camera_plugin::CopyNv12(*nv12, width_, height_,
                                  decoded_buffer_.get());
          return true;
        }
        return copy_yuy2(compressedData, compressedSize, decoded_buffer_.get(),
                         in_stride, width_, height_) == 0;
      };
      if (!gl_) {
        // The Vulkan preview: no GL at all.
        using Drawn = camera_plugin::VkPreview::Drawn;
        Drawn result = Drawn::kNotImported;
        if (vk_preview_ && from_dmabuf) {
          const PreviewGl::DmaBuf p = dmabuf_picture();
          result = vk_preview_->DrawDmaBuf(
              {p.fd, p.offset, static_cast<uint32_t>(p.stride), p.chroma_fd,
               p.chroma_offset, static_cast<uint32_t>(p.chroma_stride)});
          if (result == Drawn::kNotImported && !vk_preview_->CanImport()) {
            // Copied from now on, and not asked for when the stream starts
            // again.
            ihs::log::warn("[CameraStream] dma-bufs cannot be drawn: copying.");
            dmabuf_ = false;
          }
        }
        // Copied where the dma-buf could not be drawn from, or a picture is
        // waited for.
        bool copied = !from_dmabuf;
        if (from_dmabuf && (result == Drawn::kNotImported || keep_next_)) {
          copied = copy_dmabuf();
        }
        if (result == Drawn::kNotImported) {
          result = vk_preview_ && copied
                       ? vk_preview_->Draw(decoded_buffer_.get())
                       : Drawn::kFailed;
        }
        drawn = result == Drawn::kYes;
        broken = result == Drawn::kFailed;
        if (drawn) {
          kept_ = copied;
          if (copied && keep_next_) {
            keep_next_ = false;
            kept_changed_.notify_all();
          }
        }
      } else if (const plugin_common::GlContext::Scope context(*gl_);
                 context.current()) {
        if (from_dmabuf) {
          drawn = preview_gl_.DrawDmaBuf(dmabuf_picture(), framebuffer_);
          if (!drawn) {
            // Copied from now on, and not asked for when the stream starts
            // again.
            ihs::log::warn("[CameraStream] dma-bufs cannot be drawn: copying.");
            dmabuf_ = false;
          }
        }
        // What could not be drawn from the dma-buf is copied from it.
        bool copied = !from_dmabuf;
        if (!drawn && from_dmabuf) {
          copied = copy_dmabuf();
        }
        if (!drawn && copied) {
          drawn = preview_gl_.Draw(decoded_buffer_.get(), framebuffer_);
        }
        broken = !drawn;
      } else {
        // As the shell shuts down.
        ihs::log::warn("[CameraStream] no context to draw a picture with.");
      }
      if (drawn) {
        textures->MarkTextureFrameAvailable(texture_id_);
      }
    }
    if (drawn && (measuring_ || !exposed_)) {
      const auto columns = static_cast<uint32_t>(width_);
      const auto rows = static_cast<uint32_t>(height_);
      if (nv12) {
        AddLuma(plugin_common_camera::SampleLuma(
            nv12->y.data, static_cast<size_t>(nv12->y.stride), 1, columns,
            rows));
      } else if (mode_.format == CameraFormat::kYuy2) {
        AddLuma(plugin_common_camera::SampleLuma(
            in_ptr, static_cast<size_t>(in_stride), 2, columns, rows));
      } else {
        // RGB: green is most of the luma.  Only this thread swaps the buffer.
        AddLuma(plugin_common_camera::SampleLuma(
            decoded_buffer_.get() + 1, static_cast<size_t>(width_) * 3, 3,
            columns, rows));
      }
    }
    if (broken) {
      ReportFailed("The preview cannot be drawn.");
    } else if (drawn) {
      ReportShown();
    }
  } else {
    ihs::log::error("[CameraStream] a picture could not be decoded.");
  }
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

void camera_stream::ReportShown() {
  if (shown_ || failed_) {
    return;
  }
  shown_ = true;
  if (on_change) {
    on_change(run_, nullptr);
  }
}

void camera_stream::ReportFailed(const char* why) {
  if (failed_) {
    return;
  }
  failed_ = true;
  if (on_change) {
    on_change(run_, why);
  }
}

void camera_stream::OnStartTimeout(void* data, uint64_t /* expirations */) {
  if (auto* self = static_cast<camera_stream*>(data); !self->shown_) {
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
  if (self->dmabuf_) {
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
bool camera_stream::ReadPreview(std::vector<uint8_t>& rgb) const {
  const plugin_common::GlContext::Scope context(*gl_);
  if (!context.current() || framebuffer_ == 0) {
    ihs::log::error("[camera_stream] takePicture: no context to read with");
    return false;
  }
  const size_t pixels = static_cast<size_t>(width_) * height_;
  std::vector<uint8_t> rgba(pixels * 4);
  glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(0, 0, width_, height_, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
  const GLenum error = glGetError();
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (error != GL_NO_ERROR) {
    ihs::log::error("[camera_stream] takePicture: glReadPixels: 0x{:X}", error);
    return false;
  }
  rgb.resize(pixels * 3);
  for (size_t i = 0; i < pixels; ++i) {
    rgb[i * 3] = rgba[i * 4];
    rgb[i * 3 + 1] = rgba[i * 4 + 1];
    rgb[i * 3 + 2] = rgba[i * 4 + 2];
  }
  return true;
}

// How long takePicture waits for a picture to be kept.
constexpr std::chrono::seconds kPictureWait{1};

std::optional<std::string> camera_stream::takePicture(
    const int rotation) const {
  std::vector<uint8_t> picture;
  {
    std::unique_lock lock(frame_mutex_);
    if (!shown_) {
      ihs::log::error("[camera_stream] takePicture: no picture yet");
      return std::nullopt;
    }
    if (!gl_ && !kept_) {
      // Drawn from the camera's dma-bufs, with nothing kept: the next picture
      // is.  The stream's thread copies it while it is drawn.
      keep_next_ = true;
      if (!kept_changed_.wait_for(lock, kPictureWait,
                                  [this] { return kept_ || !shown_; }) ||
          !kept_) {
        keep_next_ = false;
        ihs::log::error("[camera_stream] takePicture: no picture came");
        return std::nullopt;
      }
    }
    if (!gl_) {
      // No GL preview to read back on a Vulkan backend: converted here, from
      // the picture last shown.
      picture.resize(static_cast<size_t>(width_) *
                     static_cast<size_t>(height_) * 3);
      camera_plugin::PictureToRgb(mode_.format, decoded_buffer_.get(), width_,
                                  height_, picture.data());
    } else if (mode_.format != CameraFormat::kMjpeg) {
      // The preview has it in RGB already, converted on the GPU.  The lock
      // keeps the next frame from being drawn meanwhile.
      if (!ReadPreview(picture)) {
        return std::nullopt;
      }
    } else {
      picture.assign(
          decoded_buffer_.get(),
          decoded_buffer_.get() + static_cast<size_t>(width_) * height_ * 3);
    }
  }

  picture =
      camera_plugin::TurnRgb(std::move(picture), width_, height_, rotation);
  const bool sideways = rotation == 90 || rotation == 270;

  const auto directory =
      plugin_common_glib::UserDirectory(G_USER_DIRECTORY_PICTURES);
  std::error_code error;
  auto file = plugin_common_glib::CreateUserFile(
      directory,
      "PhotoCapture_" + plugin_common::TimeTools::GetCurrentTimeString(),
      kPictureCaptureExtension, error);
  if (!file) {
    ihs::log::error(
        "[camera_stream] takePicture: cannot create a file in {}: {}",
        directory.string(), error.message());
    return std::nullopt;
  }

  FILE* out = fdopen(file->fd(), "wb");
  if (!out) {
    ihs::log::error("[camera_stream] takePicture: fdopen: {}",
                    std::strerror(errno));
    file->Discard();
    return std::nullopt;
  }
  file->Release();  // |out| owns the descriptor now

  bool saved = write_jpeg(out, picture.data(), sideways ? height_ : width_,
                          sideways ? width_ : height_, 90);
  if (fclose(out) != 0) {
    saved = false;
  }
  if (!saved) {
    file->Discard();
    return std::nullopt;
  }
  ihs::log::debug("[camera_stream] picture saved to {}", file->path().string());
  return file->path().string();
}

// Frames with the flash on before the exposure may be taken as settled: those
// under way when it was lit come first.
constexpr int kFlashMinFrames = 20;
// The same for a stream that has just started.
constexpr int kStartMinFrames = 10;
// How long exposure may take to settle.  The picture is taken anyway then.
constexpr std::chrono::seconds kExposureWait{4};

void camera_stream::AddLuma(const double luma) {
  const std::lock_guard lock(luma_mutex_);
  settled_ = settler_.Add(luma, std::nullopt);
  luma_ = luma;
  ++measured_;
  if (!exposed_ && settled_ && measured_ >= kStartMinFrames) {
    exposed_ = true;
  }
  luma_changed_.notify_all();
}

std::optional<double> camera_stream::WaitForExposure(const int least) {
  std::unique_lock lock(luma_mutex_);
  settler_ = {};
  measured_ = 0;
  settled_ = false;
  measuring_ = true;
  const bool settled = luma_changed_.wait_for(lock, kExposureWait, [&] {
    return picture_ended_ || (settled_ && measured_ >= least);
  });
  measuring_ = false;
  // Not waited for again, also when it did not settle in time.
  exposed_ = true;
  if (picture_ended_ || measured_ == 0) {
    return std::nullopt;
  }
  ihs::log::debug("[camera_stream] luma {:.1f} after {} frames{}", luma_,
                  measured_, settled ? "" : ", exposure not settled");
  return luma_;
}

std::optional<std::string> camera_stream::SettledPicture(
    const Flash flash,
    const int rotation,
    const std::function<void(bool on)>& light) {
  const auto ended = [this] {
    const std::lock_guard lock(luma_mutex_);
    return picture_ended_;
  };
  bool lit = flash == Flash::kAlways;
  std::optional<double> luma;
  if (!lit) {
    luma = WaitForExposure(exposed_ ? 1 : kStartMinFrames);
  }
  if (flash == Flash::kAuto) {
    // PipeWire does not give the sensor's gain.
    lit = luma && plugin_common_camera::IsDark(*luma, std::nullopt);
    ihs::log::debug("[camera_stream] {}",
                    lit ? "dark: with the flash" : "light enough: no flash");
  }
  if (lit && !ended()) {
    light(true);
    WaitForExposure(kFlashMinFrames);
  }
  auto path = ended() ? std::nullopt : takePicture(rotation);
  if (lit) {
    light(false);
  }
  return path;
}

void camera_stream::takeSettledPicture(
    const Flash flash,
    const int rotation,
    std::function<void(bool on)> light,
    std::function<void(std::optional<std::string>)> done) {
  EndPicture();
  {
    const std::lock_guard lock(luma_mutex_);
    picture_ended_ = false;
  }
  picture_busy_ = true;
  picture_thread_ =
      std::thread([this, flash, rotation, light = std::move(light),
                   done = std::move(done)] {
        auto path = SettledPicture(flash, rotation, light);
        picture_busy_ = false;
        done(std::move(path));
      });
}

void camera_stream::EndPicture() {
  if (!picture_thread_.joinable()) {
    return;
  }
  {
    const std::lock_guard lock(luma_mutex_);
    picture_ended_ = true;
  }
  luma_changed_.notify_all();
  picture_thread_.join();
}
