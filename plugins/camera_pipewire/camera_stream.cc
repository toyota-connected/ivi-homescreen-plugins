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
#include <cerrno>
#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <future>
#include <memory>
#include <sstream>
#include <utility>

#include <GLES2/gl2.h>
#include <jpeglib.h>
#include <spa/param/buffers.h>
#include <spa/param/format-utils.h>
#include <spa/param/format.h>
#include <spa/param/video/raw-utils.h>
#include <spa/param/video/raw.h>
#include <spa/pod/builder.h>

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

static int decode_yuy2(const uint8_t* input,
                       size_t input_size,
                       uint8_t* output,
                       const int width,
                       const int height) {
  if (const size_t expected_size = width * height * 2;
      input_size < expected_size) {
    ihs::log::error("[decode_yuy2] input size too small: {} < {}", input_size,
                    expected_size);
    return -1;
  }

  const uint8_t* in = input;
  uint8_t* out = output;

  for (int y = 0; y < height; ++y) {
    for (int x = 0; x < width; x += 2) {
      // Read 4 bytes: Y0 U Y1 V
      const uint8_t y0 = *in++;
      const uint8_t u = *in++;
      const uint8_t y1 = *in++;
      const uint8_t v = *in++;

      auto yuv_to_rgb = [](uint8_t y, uint8_t u, uint8_t v, uint8_t* rgb) {
        const int c = y - 16;
        const int d = u - 128;
        const int e = v - 128;

        const int r = (298 * c + 409 * e + 128) >> 8;
        const int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
        const int b = (298 * c + 516 * d + 128) >> 8;

        rgb[0] = std::clamp(r, 0, 255);
        rgb[1] = std::clamp(g, 0, 255);
        rgb[2] = std::clamp(b, 0, 255);
      };

      // Write pixel 1 (Y0)
      yuv_to_rgb(y0, u, v, out);
      out += 3;

      // Write pixel 2 (Y1)
      yuv_to_rgb(y1, u, v, out);
      out += 3;
    }
  }

  return 0;
}
//------------------------------------------------------------------------------
// Constructor
//------------------------------------------------------------------------------
camera_stream::camera_stream(flutter::PluginRegistrarDesktop* plugin_registrar,
                             std::string camera_id,
                             const int width,
                             const int height)
    : registrar_(plugin_registrar),
      width_(width),
      height_(height),
      camera_id_(std::move(camera_id)) {
  // Allocate RGB buffer for frames
  decoded_buffer_.reset(new uint8_t[width_ * height_ * 3]);
  std::memset(decoded_buffer_.get(), 0, width_ * height_ * 3);

  // Create the Flutter PixelBufferTexture
  auto pixel_buffer_texture = std::make_unique<flutter::PixelBufferTexture>(
      [this](size_t /*width*/,
             size_t /*height*/) -> const FlutterDesktopPixelBuffer* {
        static FlutterDesktopPixelBuffer pixel_buffer = {};
        static std::mutex s_mutex;
        std::lock_guard lock(s_mutex);

        pixel_buffer.width = width_;
        pixel_buffer.height = height_;
        pixel_buffer.buffer = decoded_buffer_.get();

        pixel_buffer.release_context = nullptr;
        pixel_buffer.release_callback = nullptr;
        return &pixel_buffer;
      });

  registrar_->texture_registrar()->TextureMakeCurrent();

  glGenFramebuffers(1, &framebuffer_);
  glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);

  glGenTextures(1, &gl_texture_);
  glClearColor(1.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);

  glBindTexture(GL_TEXTURE_2D, gl_texture_);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameterf(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, width, height, 0, GL_RGBA,
               GL_UNSIGNED_BYTE, nullptr);
  glBindTexture(GL_TEXTURE_2D, 0);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                         gl_texture_, 0);

  if (auto status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
      status != GL_FRAMEBUFFER_COMPLETE) {
    ihs::log::error("[camera_plugin] framebufferStatus: 0x{:X}", status);
  }

  glFinish();
  glBindFramebuffer(GL_FRAMEBUFFER, 0);

  registrar_->texture_registrar()->TextureClearCurrent();

  descriptor = {
      .struct_size = sizeof(FlutterDesktopGpuSurfaceDescriptor),
      .handle = &gl_texture_,
      .width = static_cast<size_t>(width),
      .height = static_cast<size_t>(height),
      .visible_width = static_cast<size_t>(width),
      .visible_height = static_cast<size_t>(height),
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
    if (textures->TextureMakeCurrent()) {
      glDeleteFramebuffers(1, &framebuffer_);
      glDeleteTextures(1, &gl_texture_);
      textures->TextureClearCurrent();
    }
    framebuffer_ = 0;
    gl_texture_ = 0;
  }
  if (texture_id_ >= 0) {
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

    // For example, request an MJPEG format or any other video format
    // building an SPA_POD with resolution, etc. This is just a stub:

    // Build the SPA format param
    std::vector<uint8_t> pod_buffer(1024);
    auto builder = ((struct spa_pod_builder){
        (pod_buffer.data()),
        (static_cast<unsigned int>(pod_buffer.size())),
        0,
        {},
        {}});
    spa_rectangle rect = {static_cast<uint32_t>(width_),
                          static_cast<uint32_t>(height_)};
    spa_fraction fps = {30, 1};

    const spa_pod* params[1];

    const char* env_value = std::getenv("CAMERA_OUTPUT_FORMAT");
    if (std::string format_env = env_value ? env_value : "";
        format_env == "MJPEG") {
      camera_output_format = "MJPEG";
    } else if (format_env == "YUY2") {
      camera_output_format = "YUY2";
    } else {
      ihs::log::error(
          "CAMERA_OUTPUT_FORMAT is set to an unsupported value ('{}'). "
          "Supported values: MJPEG, YUY2. Defaulting to YUY2.",
          format_env);
      camera_output_format = "YUY2";
    }

    ihs::log::debug("[CameraStream] camera_output_format is set to {}",
                    camera_output_format);

    if (camera_output_format == "MJPEG") {
      params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
          &builder, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
          SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
          SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_mjpg),
          SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&rect),
          SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&fps)));
    } else if (camera_output_format == "YUY2") {
      params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
          &builder, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
          SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
          SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
          SPA_FORMAT_VIDEO_format, SPA_POD_Id(SPA_VIDEO_FORMAT_YUY2),
          SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&rect),
          SPA_FORMAT_VIDEO_framerate, SPA_POD_Fraction(&fps)));
    }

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
  // Process 2 rows at a time (because I420 is 4:2:0)
  for (int j = 0; j < height; j += 2) {
    const uint8_t* row0 = src + j * src_stride;
    const uint8_t* row1 =
        (j + 1 < height) ? (src + (j + 1) * src_stride) : row0;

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
  const auto* in_ptr = static_cast<const uint8_t*>(spa_buf->datas[0].data);
  const int in_stride =
      (spa_buf->datas[0].chunk && spa_buf->datas[0].chunk->stride)
          ? spa_buf->datas[0].chunk->stride
          : (width_ * 2);  // YUY2 is 2 bytes per pixel

  if (!decoded_buffer_) {
    decoded_buffer_.reset(new uint8_t[width_ * height_ * 3]);
  }

  int ret = -1;
  if (camera_output_format == "YUY2") {
    ret = decode_yuy2(compressedData, compressedSize, decoded_buffer_.get(),
                      width_, height_);

    const int y_stride = width_;
    const int u_stride = width_ / 2;
    const int v_stride = width_ / 2;
    std::vector<uint8_t> y(static_cast<size_t>(y_stride) * height_);
    std::vector<uint8_t> u(static_cast<size_t>(u_stride) * (height_ / 2));
    std::vector<uint8_t> v(static_cast<size_t>(v_stride) * (height_ / 2));

    YUY2ToI420Planes(in_ptr, in_stride, width_, height_, y.data(), y_stride,
                     u.data(), u_stride, v.data(), v_stride);

    if (on_image_frame) {
      on_image_frame(y.data(), y_stride, u.data(), u_stride, v.data(), v_stride,
                     width_, height_, "I420");
    }
  } else if (camera_output_format == "MJPEG") {
    ret = decode_mjpeg(compressedData, compressedSize, decoded_buffer_.get(),
                       width_, height_);
  } else {
    ihs::log::debug("camera_output_format {}", camera_output_format);
  }

  if (ret == 0) {
    {
      std::lock_guard lock(frame_mutex_);
      new_frame_available_ = true;
      registrar_->texture_registrar()->TextureMakeCurrent();
      glBindFramebuffer(GL_FRAMEBUFFER, framebuffer_);
      glViewport(0, 0, width_, height_);

      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, gl_texture_);
      glUniform1i(0, 0);
      glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER,
                      GL_LINEAR_MIPMAP_LINEAR);

      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, width_, height_, 0, GL_RGB,
                   GL_UNSIGNED_BYTE, decoded_buffer_.get());
      glGenerateMipmap(GL_TEXTURE_2D);

      glBindFramebuffer(GL_FRAMEBUFFER, 0);

      registrar_->texture_registrar()->TextureClearCurrent();
      registrar_->texture_registrar()->MarkTextureFrameAvailable(texture_id_);
    }
    ReportShown();
  } else {
    ihs::log::error("[CameraStream] mjpeg decode failed.");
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
// (PW_STREAM_FLAG_MAP_BUFFERS), so memory that can be mapped is asked for.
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
  params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
      &builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
      SPA_PARAM_BUFFERS_dataType,
      SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) |
                               (1 << SPA_DATA_MemPtr))));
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
std::optional<std::string> camera_stream::takePicture() const {
  if (!decoded_buffer_) {
    ihs::log::error("[camera_stream] takePicture: no frame yet");
    return std::nullopt;
  }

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

  bool saved = write_jpeg(out, decoded_buffer_.get(), width_, height_, 90);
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
