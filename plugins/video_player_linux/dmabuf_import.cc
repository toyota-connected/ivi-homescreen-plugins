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

#include "dmabuf_import.h"

#include <sys/stat.h>
#include <unistd.h>
#include <cmath>

#include <algorithm>
#include <array>
#include <cstring>
#include <string>
#include <string_view>

#include <gst/allocators/gstdmabuf.h>

#include "logging/logging.h"

namespace video_player_linux::dmabuf_import {
namespace {

constexpr EGLint kNv12 = 0x3231564e;  // DRM_FORMAT_NV12
constexpr EGLint kR8 = 0x20203852;    // DRM_FORMAT_R8
constexpr EGLint kGr88 = 0x38385247;  // DRM_FORMAT_GR88
constexpr EGLint kYu12 = 0x32315559;  // DRM_FORMAT_YUV420

// DRM_FORMAT_MOD_BROADCOM_SAND128: the vendor in the top byte, the layout in
// the low one, and the column height in between.
constexpr uint64_t kSand128 = 0x0700000000000004;
constexpr uint64_t kSandParamMask = 0x00ffffffffffff00;
constexpr EGLint kColumnWidth = 128;

uint64_t Sand128(const EGLint column_height) {
  return kSand128 | (static_cast<uint64_t>(column_height) << 8);
}

bool Lists(const dmabuf_probe::EglCaps& caps, const EGLint fourcc) {
  // An empty list: the driver did not say; let the import decide.
  return caps.formats.empty() ||
         std::find(caps.formats.begin(), caps.formats.end(),
                   static_cast<uint32_t>(fourcc)) != caps.formats.end();
}

// Marks a cached image's memory as freed by the decoder.  |data| is the
// entry's flag, owned by the memory's qdata.
void OnMemoryFreed(gpointer data) {
  auto* gone = static_cast<std::shared_ptr<std::atomic<bool>>*>(data);
  (*gone)->store(true);
  delete gone;
}

GQuark ImageQuark() {
  static const GQuark quark =
      g_quark_from_static_string("video-player-dmabuf-image");
  return quark;
}

EGLint ColorSpaceHint(const GstVideoColorimetry& c) {
  switch (c.matrix) {
    case GST_VIDEO_COLOR_MATRIX_BT709:
      return EGL_ITU_REC709_EXT;
    case GST_VIDEO_COLOR_MATRIX_BT2020:
      return EGL_ITU_REC2020_EXT;
    default:
      return EGL_ITU_REC601_EXT;
  }
}

EGLint RangeHint(const GstVideoColorimetry& c) {
  return c.range == GST_VIDEO_COLOR_RANGE_0_255 ? EGL_YUV_FULL_RANGE_EXT
                                                : EGL_YUV_NARROW_RANGE_EXT;
}

}  // namespace

const char* ModeName(const Mode mode) {
  return mode == Mode::kExternal ? "external texture" : "per-plane";
}

void YuvToRgb(const GstVideoColorimetry& color,
              std::array<float, 9>& matrix,
              std::array<float, 3>& offset) {
  gdouble kr = 0.299;
  gdouble kb = 0.114;
  if (!gst_video_color_matrix_get_Kr_Kb(color.matrix, &kr, &kb)) {
    kr = 0.299;  // unknown or RGB: BT.601
    kb = 0.114;
  }
  const double kg = 1.0 - kr - kb;
  const bool full = color.range == GST_VIDEO_COLOR_RANGE_0_255;
  const double ys = full ? 1.0 : 255.0 / 219.0;
  const double cs = full ? 1.0 : 255.0 / 224.0;
  offset = {full ? 0.0f : 16.0f / 255.0f, 128.0f / 255.0f, 128.0f / 255.0f};
  // Columns: the Y, U and V terms of R, G and B.
  matrix = {
      static_cast<float>(ys),
      static_cast<float>(ys),
      static_cast<float>(ys),
      0.0f,
      static_cast<float>(-cs * 2.0 * kb * (1.0 - kb) / kg),
      static_cast<float>(cs * 2.0 * (1.0 - kb)),
      static_cast<float>(cs * 2.0 * (1.0 - kr)),
      static_cast<float>(-cs * 2.0 * kr * (1.0 - kr) / kg),
      0.0f,
  };
}

void ApplyBalance(const Balance& balance,
                  std::array<float, 9>& matrix,
                  std::array<float, 3>& offset) {
  if (balance.IsDefault()) {
    return;
  }
  // No contrast at all would leave nothing to move by the brightness.
  const float contrast = std::max(balance.contrast, 1.0f / 256.0f);
  const float turn = balance.hue * static_cast<float>(G_PI);
  const float c = balance.saturation * std::cos(turn);
  const float s = balance.saturation * std::sin(turn);
  // u' = c * u + s * v and v' = c * v - s * u, so the U column takes part of
  // the V column and the reverse.
  for (size_t row = 0; row < 3; ++row) {
    const float u = matrix[3 + row];
    const float v = matrix[6 + row];
    matrix[row] *= contrast;
    matrix[3 + row] = c * u - s * v;
    matrix[6 + row] = s * u + c * v;
  }
  // Brightness is a share of full scale, added to the luma after its scale.
  offset[0] -= balance.brightness / contrast;
}

void RgbBalance(const GstVideoColorimetry& color,
                const Balance& balance,
                std::array<float, 9>& matrix,
                std::array<float, 3>& offset) {
  matrix = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
  offset = {0.0f, 0.0f, 0.0f};
  if (balance.IsDefault()) {
    return;
  }
  // rgb = m * yuv, with yuv less its offset.  So yuv = inverse(m) * rgb, and
  // the picture wanted is b * yuv + a brightness, b being m with the settings
  // folded in: rgb' = b * inverse(m) * rgb + what the brightness adds.
  std::array<float, 9> m{};
  std::array<float, 3> plain{};
  YuvToRgb(color, m, plain);
  std::array<float, 9> b = m;
  std::array<float, 3> moved = plain;
  ApplyBalance(balance, b, moved);
  const auto at = [&m](const size_t row, const size_t col) {
    return static_cast<double>(m[col * 3 + row]);
  };
  const double det = at(0, 0) * (at(1, 1) * at(2, 2) - at(1, 2) * at(2, 1)) -
                     at(0, 1) * (at(1, 0) * at(2, 2) - at(1, 2) * at(2, 0)) +
                     at(0, 2) * (at(1, 0) * at(2, 1) - at(1, 1) * at(2, 0));
  if (std::abs(det) < 1e-9) {
    return;
  }
  std::array<double, 9> inv{};  // column-major
  for (size_t row = 0; row < 3; ++row) {
    for (size_t col = 0; col < 3; ++col) {
      // The cofactor of (col, row), over the determinant.
      const size_t r0 = (col + 1) % 3;
      const size_t r1 = (col + 2) % 3;
      const size_t c0 = (row + 1) % 3;
      const size_t c1 = (row + 2) % 3;
      inv[col * 3 + row] =
          (at(r0, c0) * at(r1, c1) - at(r0, c1) * at(r1, c0)) / det;
    }
  }
  for (size_t row = 0; row < 3; ++row) {
    for (size_t col = 0; col < 3; ++col) {
      double sum = 0.0;
      for (size_t k = 0; k < 3; ++k) {
        sum += static_cast<double>(b[k * 3 + row]) * inv[col * 3 + k];
      }
      matrix[col * 3 + row] = static_cast<float>(sum);
    }
    // The luma column times what the offset moved by.
    offset[row] = b[row] * (plain[0] - moved[0]);
  }
}

bool FillColorimetry(const GstCaps* caps, GstVideoColorimetry& color) {
  GstVideoInfo info;
  if (!gst_video_info_from_caps(&info, caps)) {
    return false;
  }
  const bool yuv = GST_VIDEO_INFO_IS_YUV(&info);
  const gchar* text =
      gst_structure_get_string(gst_caps_get_structure(caps, 0), "colorimetry");
  if ((!yuv && !GST_VIDEO_INFO_IS_GRAY(&info)) || !text ||
      !gst_video_colorimetry_from_string(&color, text)) {
    return false;  // nothing given: everyone takes the same defaults
  }
  bool filled = false;
  if (color.matrix == GST_VIDEO_COLOR_MATRIX_UNKNOWN) {
    const GstVideoColorMatrix standard =
        GST_VIDEO_INFO_COLORIMETRY(&info).matrix;
    color.matrix = standard == GST_VIDEO_COLOR_MATRIX_UNKNOWN
                       ? GST_VIDEO_COLOR_MATRIX_BT601
                       : standard;
    filled = true;
  }
  if (yuv && color.range == GST_VIDEO_COLOR_RANGE_UNKNOWN) {
    color.range = GST_VIDEO_COLOR_RANGE_16_235;
    filled = true;
  }
  return filled;
}

GstCaps* YuvCaps(const GstCaps* caps, const char* format) {
  GstCaps* yuv = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING,
                                     format, nullptr);
  GstVideoInfo info;
  if (gst_video_info_from_caps(&info, caps) && GST_VIDEO_INFO_IS_GRAY(&info)) {
    const bool limited =
        GST_VIDEO_INFO_COLORIMETRY(&info).range == GST_VIDEO_COLOR_RANGE_16_235;
    gst_caps_set_simple(yuv, "colorimetry", G_TYPE_STRING,
                        limited ? "2:4:0:0" : "1:4:0:0", nullptr);
  }
  return yuv;
}

bool IsColumnNv12(const GstVideoFormat format) {
  const gchar* name = gst_video_format_to_string(format);
  return name != nullptr && std::string_view(name) == "NV12_128C8";
}

ColumnLayout ColumnNv12Layout(const EGLint width,
                              const EGLint height,
                              const EGLint y_tiles,
                              const bool split) {
  ColumnLayout layout;
  layout.columns_width =
      (width + kColumnWidth - 1) / kColumnWidth * kColumnWidth;
  const EGLint luma_rows = (y_tiles > 0 ? y_tiles : (height + 7) / 8) * 8;
  const EGLint chroma_rows = luma_rows / 2;
  if (split) {
    layout.modifier = kSand128;
    layout.rows = {luma_rows, chroma_rows};
    layout.pitch = layout.rows;
  } else {
    layout.modifier = Sand128(luma_rows + chroma_rows);
    layout.rows = {luma_rows + chroma_rows, 0};
    layout.offset = {0, luma_rows * kColumnWidth};
    layout.pitch = {layout.columns_width, layout.columns_width};
  }
  return layout;
}

bool Importer::ColumnUsable(const dmabuf_probe::EglCaps& caps) {
  if (!Usable(caps, Mode::kExternal) || !caps.egl_modifiers) {
    return false;
  }
  return std::any_of(
      caps.nv12_modifiers.begin(), caps.nv12_modifiers.end(),
      [](const uint64_t m) { return (m & ~kSandParamMask) == kSand128; });
}

bool Importer::Usable(const dmabuf_probe::EglCaps& caps, const Mode mode) {
  if (!caps.egl_import || !caps.gl_image) {
    return false;
  }
  if (mode == Mode::kExternal) {
    return caps.gl_external && Lists(caps, kNv12);
  }
  return Lists(caps, kR8) && Lists(caps, kGr88);
}

bool Importer::Init(const Mode mode, const dmabuf_probe::EglCaps& caps) {
  mode_ = mode;
  external_yu12_ = Lists(caps, kYu12);
  display_ = eglGetCurrentDisplay();
  create_image_ = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
      eglGetProcAddress("eglCreateImageKHR"));
  destroy_image_ = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
      eglGetProcAddress("eglDestroyImageKHR"));
  image_target_ = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
      eglGetProcAddress("glEGLImageTargetTexture2DOES"));
  // Optional: without a fence each frame waits for its draw instead.
  if (const char* ext = eglQueryString(display_, EGL_EXTENSIONS);
      ext != nullptr && std::strstr(ext, "EGL_KHR_fence_sync") != nullptr) {
    create_sync_ = reinterpret_cast<PFNEGLCREATESYNCKHRPROC>(
        eglGetProcAddress("eglCreateSyncKHR"));
    destroy_sync_ = reinterpret_cast<PFNEGLDESTROYSYNCKHRPROC>(
        eglGetProcAddress("eglDestroySyncKHR"));
    client_wait_sync_ = reinterpret_cast<PFNEGLCLIENTWAITSYNCKHRPROC>(
        eglGetProcAddress("eglClientWaitSyncKHR"));
    if (create_sync_ == nullptr || destroy_sync_ == nullptr ||
        client_wait_sync_ == nullptr) {
      create_sync_ = nullptr;
    }
  }
  ihs::log::info("[VideoPlayer] dma-buf import: frame release {}",
                 create_sync_ != nullptr ? "by EGL fence" : "by glFinish");
  return display_ != EGL_NO_DISPLAY && create_image_ != nullptr &&
         destroy_image_ != nullptr && image_target_ != nullptr;
}

EGLImageKHR Importer::CreateImage(const EGLint fourcc,
                                  const EGLint width,
                                  const EGLint height,
                                  const int fd,
                                  const EGLint offset,
                                  const EGLint pitch,
                                  const EGLint* extra) {
  std::array<EGLint, 32> attribs{};
  size_t n = 0;
  for (const EGLint v :
       {EGL_WIDTH, width, EGL_HEIGHT, height, EGL_LINUX_DRM_FOURCC_EXT, fourcc,
        EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, offset,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, pitch}) {
    attribs[n++] = v;
  }
  for (; extra != nullptr && *extra != EGL_NONE && n + 3 < attribs.size();
       extra += 2) {
    attribs[n++] = extra[0];
    attribs[n++] = extra[1];
  }
  attribs[n] = EGL_NONE;
  return create_image_(display_, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr,
                       attribs.data());
}

GLuint Importer::BindTexture(const GLenum target, EGLImageKHR image) {
  GLuint tex = 0;
  glGenTextures(1, &tex);
  glBindTexture(target, tex);
  glTexParameteri(target, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  image_target_(target, image);
  glBindTexture(target, 0);
  return tex;
}

Frame Importer::Import(GstBuffer* buffer, const GstVideoInfo& info) {
  const GstVideoFormat format = GST_VIDEO_INFO_FORMAT(&info);
  const bool column = IsColumnNv12(format);
  if (format != GST_VIDEO_FORMAT_NV12 && format != GST_VIDEO_FORMAT_I420 &&
      !column) {
    last_reason_ = "not NV12 or I420";
    return {};
  }
  if (column && mode_ != Mode::kExternal) {
    last_reason_ = "column NV12 needs an external texture";
    return {};
  }
  const bool i420 = format == GST_VIDEO_FORMAT_I420;
  if (i420 && mode_ == Mode::kExternal && !external_yu12_) {
    last_reason_ = "EGL does not list YU12";
    return {};
  }
  const guint n_planes = i420 ? 3 : 2;
  const guint n_mem = gst_buffer_n_memory(buffer);
  for (guint i = 0; i < n_mem; ++i) {
    if (!gst_is_dmabuf_memory(gst_buffer_peek_memory(buffer, i))) {
      last_reason_ = "not a dma-buf";
      return {};  // system memory: the upload path's case, not a failure
    }
  }

  // Each plane's fd and offset within it: GstVideoMeta when the decoder
  // padded or offset its planes, the negotiated layout otherwise.
  const GstVideoMeta* meta = gst_buffer_get_video_meta(buffer);
  const auto frame_width = static_cast<EGLint>(GST_VIDEO_INFO_WIDTH(&info));
  const auto frame_height = static_cast<EGLint>(GST_VIDEO_INFO_HEIGHT(&info));
  // What the images cover: the picture.  Column NV12 is laid out by its whole
  // frame and is not known to arrive padded, so it is left as it is.
  const bool cropped = !column && pad_right_ >= 0 && pad_bottom_ >= 0 &&
                       pad_right_ < frame_width && pad_bottom_ < frame_height;
  const EGLint width = cropped ? frame_width - pad_right_ : frame_width;
  const EGLint height = cropped ? frame_height - pad_bottom_ : frame_height;
  GstMemory* plane0_mem = nullptr;
  std::array<int, 3> fd{};
  std::array<EGLint, 3> offset{};
  std::array<EGLint, 3> pitch{};
  for (guint p = 0; p < n_planes; ++p) {
    const gsize plane_offset = meta != nullptr
                                   ? meta->offset[p]
                                   : GST_VIDEO_INFO_PLANE_OFFSET(&info, p);
    pitch[p] = static_cast<EGLint>(meta != nullptr
                                       ? meta->stride[p]
                                       : GST_VIDEO_INFO_PLANE_STRIDE(&info, p));
    guint idx = 0;
    guint len = 0;
    gsize skip = 0;
    if (!gst_buffer_find_memory(buffer, plane_offset, 1, &idx, &len, &skip)) {
      ++failures_;
      return {};
    }
    GstMemory* mem = gst_buffer_peek_memory(buffer, idx);
    if (p == 0) {
      plane0_mem = mem;
    }
    fd[p] = gst_dmabuf_memory_get_fd(mem);
    offset[p] = static_cast<EGLint>(mem->offset + skip);
  }

  // Column NV12: GStreamer describes it as tiles, and its plane offsets are
  // those of plain NV12, of no use here.  See ColumnLayout.
  uint64_t modifier = 0;
  if (column) {
    const bool split = n_mem == 2;
    const ColumnLayout layout = ColumnNv12Layout(
        frame_width, frame_height,
        meta != nullptr ? GST_VIDEO_TILE_Y_TILES(meta->stride[0]) : 0, split);
    modifier = layout.modifier;
    if (split) {
      for (guint p = 0; p < 2; ++p) {
        GstMemory* mem = gst_buffer_peek_memory(buffer, p);
        fd[p] = gst_dmabuf_memory_get_fd(mem);
        offset[p] = static_cast<EGLint>(mem->offset);
      }
    } else {
      fd[1] = fd[0];
      offset[1] = offset[0];
    }
    // Against each dma-buf's real size: the driver reads by these numbers.
    for (guint p = 0; p < 2; ++p) {
      offset[p] += layout.offset[p];
      pitch[p] = layout.pitch[p];
      const off_t needed = static_cast<off_t>(layout.rows[p]) *
                               static_cast<off_t>(layout.columns_width) +
                           (split ? offset[p] : offset[0]);
      const off_t size = lseek(fd[p], 0, SEEK_END);
      if (n_mem > 2 || (layout.rows[p] != 0 && size >= 0 && size < needed)) {
        last_reason_ = "column NV12 in an unexpected layout";
        if (failures_++ == 0) {
          ihs::log::warn(
              "[VideoPlayer] dma-buf import: column NV12 buffer {} of {} rows "
              "a column needs {} bytes and has {} ({} memories)",
              p, layout.rows[p], static_cast<long long>(needed),
              static_cast<long long>(size), n_mem);
        }
        return {};
      }
    }
  }

  struct stat st {};
  if (fstat(fd[0], &st) != 0) {
    ++failures_;
    return {};
  }
  // Width and height first: a change of either clears the cache below.
  const std::vector<uint64_t> layout = {
      static_cast<uint64_t>(width),     static_cast<uint64_t>(height),
      static_cast<uint64_t>(format),    static_cast<uint64_t>(offset[0]),
      static_cast<uint64_t>(offset[1]), static_cast<uint64_t>(offset[2]),
      static_cast<uint64_t>(pitch[0]),  static_cast<uint64_t>(pitch[1]),
      static_cast<uint64_t>(pitch[2]),  modifier};
  // Images whose memory the decoder has freed (a new pool, a flush) pin
  // that memory until destroyed.
  for (auto it = cache_.begin(); it != cache_.end();) {
    if (it->gone->load()) {
      Destroy(*it);
      it = cache_.erase(it);
    } else {
      ++it;
    }
  }
  // A new frame size means a new pool: the cached images pin the old one's
  // dma-bufs, so let them go.
  if (!cache_.empty() && (cache_.front().layout[0] != layout[0] ||
                          cache_.front().layout[1] != layout[1])) {
    for (auto& e : cache_) {
      Destroy(e);
    }
    cache_.clear();
  }
  for (auto& e : cache_) {
    if (e.dev == static_cast<uint64_t>(st.st_dev) &&
        e.ino == static_cast<uint64_t>(st.st_ino) && e.layout == layout) {
      e.last_used = ++tick_;
      failures_ = 0;
      return e.frame;
    }
  }

  Entry e;
  last_reason_ = "eglCreateImage failed";
  // 4:2:0: the chroma planes are half the size, rounded up.
  const EGLint cw = (width + 1) / 2;
  const EGLint ch = (height + 1) / 2;
  if (mode_ == Mode::kExternal) {
    const GstVideoColorimetry& color = GST_VIDEO_INFO_COLORIMETRY(&info);
    std::array<EGLint, 19> extra{EGL_DMA_BUF_PLANE1_FD_EXT,
                                 fd[1],
                                 EGL_DMA_BUF_PLANE1_OFFSET_EXT,
                                 offset[1],
                                 EGL_DMA_BUF_PLANE1_PITCH_EXT,
                                 pitch[1],
                                 EGL_YUV_COLOR_SPACE_HINT_EXT,
                                 ColorSpaceHint(color),
                                 EGL_SAMPLE_RANGE_HINT_EXT,
                                 RangeHint(color),
                                 EGL_NONE,
                                 EGL_NONE,
                                 EGL_NONE,
                                 EGL_NONE,
                                 EGL_NONE,
                                 EGL_NONE,
                                 EGL_NONE,
                                 EGL_NONE,
                                 EGL_NONE};
    if (i420) {
      const EGLint plane2[] = {EGL_DMA_BUF_PLANE2_FD_EXT,     fd[2],
                               EGL_DMA_BUF_PLANE2_OFFSET_EXT, offset[2],
                               EGL_DMA_BUF_PLANE2_PITCH_EXT,  pitch[2]};
      std::copy(std::begin(plane2), std::end(plane2), extra.begin() + 10);
    }
    if (column) {
      const auto lo = static_cast<EGLint>(modifier & 0xffffffff);
      const auto hi = static_cast<EGLint>(modifier >> 32);
      const EGLint modifiers[] = {EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, lo,
                                  EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, hi,
                                  EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT, lo,
                                  EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT, hi};
      std::copy(std::begin(modifiers), std::end(modifiers), extra.begin() + 10);
    }
    e.images[0] = CreateImage(i420 ? kYu12 : kNv12, width, height, fd[0],
                              offset[0], pitch[0], extra.data());
  } else {
    e.images[0] =
        CreateImage(kR8, width, height, fd[0], offset[0], pitch[0], nullptr);
    for (guint p = 1; p < n_planes && e.images[p - 1] != EGL_NO_IMAGE_KHR;
         ++p) {
      e.images[p] = CreateImage(i420 ? kR8 : kGr88, cw, ch, fd[p], offset[p],
                                pitch[p], nullptr);
    }
  }
  bool created = e.images[0] != EGL_NO_IMAGE_KHR;
  for (guint p = 1; mode_ == Mode::kPlanes && p < n_planes; ++p) {
    created = created && e.images[p] != EGL_NO_IMAGE_KHR;
  }
  if (!created) {
    if (failures_++ == 0) {
      ihs::log::warn(
          "[VideoPlayer] dma-buf import: eglCreateImage failed "
          "(0x{:x}); uploading instead",
          eglGetError());
    }
    Destroy(e);
    return {};
  }

  e.dev = static_cast<uint64_t>(st.st_dev);
  e.ino = static_cast<uint64_t>(st.st_ino);
  e.gone = std::make_shared<std::atomic<bool>>(false);
  // Replaces (and so marks gone) an older entry for the same memory.
  gst_mini_object_set_qdata(GST_MINI_OBJECT_CAST(plane0_mem), ImageQuark(),
                            new std::shared_ptr<std::atomic<bool>>(e.gone),
                            OnMemoryFreed);
  e.layout = layout;
  if (mode_ == Mode::kExternal) {
    e.frame.tex[0] = BindTexture(GL_TEXTURE_EXTERNAL_OES, e.images[0]);
  } else {
    for (guint p = 0; p < n_planes; ++p) {
      e.frame.tex[p] = BindTexture(GL_TEXTURE_2D, e.images[p]);
    }
  }
  e.last_used = ++tick_;

  ++created_;
  if (cache_.size() >= capacity_) {
    auto oldest = std::min_element(cache_.begin(), cache_.end(),
                                   [](const Entry& a, const Entry& b) {
                                     return a.last_used < b.last_used;
                                   });
    // Used within the last |capacity_| frames: still in the pool's rotation,
    // so the pool is larger than the cache.  Grow instead of thrashing.
    if (tick_ - oldest->last_used <= capacity_ && capacity_ < kMaxEntries) {
      capacity_ = std::min(capacity_ * 2, kMaxEntries);
      ihs::log::info("[VideoPlayer] dma-buf import: image cache grown to {}",
                     capacity_);
    }
  }
  if (cache_.size() >= capacity_) {
    auto oldest = std::min_element(cache_.begin(), cache_.end(),
                                   [](const Entry& a, const Entry& b) {
                                     return a.last_used < b.last_used;
                                   });
    Destroy(*oldest);
    cache_.erase(oldest);
  }
  cache_.push_back(std::move(e));
  failures_ = 0;
  return cache_.back().frame;
}

void Importer::Count(const bool imported) {
  (imported ? imported_ : uploaded_)++;
  if ((imported_ + uploaded_) % 300 == 0) {
    ihs::log::info(
        "[VideoPlayer] dma-buf import: {} frames imported ({} images "
        "created, cache {}), {} uploaded{}",
        imported_, created_, capacity_, uploaded_,
        uploaded_ == 0 ? ""
                       : std::string(" (last reason: ") + last_reason_ + ")");
  }
}

void Importer::Submitted(GstBuffer* buffer) {
  if (create_sync_ == nullptr) {
    glFinish();
    return;
  }
  EGLSyncKHR sync = create_sync_(display_, EGL_SYNC_FENCE_KHR, nullptr);
  if (sync == EGL_NO_SYNC_KHR) {
    glFinish();
    ReleaseHeld();
    return;
  }
  // Submit the draw and the fence; the wait need not flush.
  glFlush();
  // The previous frame was drawn a frame period ago; its fence has normally
  // signaled by now.
  ReleaseHeld();
  held_ = {gst_buffer_ref(buffer), sync};
}

void Importer::Release(Held& held) const {
  if (held.sync != EGL_NO_SYNC_KHR) {
    destroy_sync_(display_, held.sync);
  }
  if (held.buffer != nullptr) {
    gst_buffer_unref(held.buffer);
  }
  held = {};
}

void Importer::ReleaseLate() {
  for (auto it = late_.begin(); it != late_.end();) {
    if (client_wait_sync_(display_, it->sync, 0, 0) ==
        EGL_TIMEOUT_EXPIRED_KHR) {
      ++it;
      continue;
    }
    Release(*it);
    it = late_.erase(it);
  }
}

void Importer::ReleaseHeld() {
  ReleaseLate();
  if (held_.sync != EGL_NO_SYNC_KHR &&
      client_wait_sync_(display_, held_.sync, 0, kFenceWaitNs) ==
          EGL_TIMEOUT_EXPIRED_KHR) {
    if (!late_warned_) {
      late_warned_ = true;
      ihs::log::warn(
          "[VideoPlayer] dma-buf import: the GPU is over {} ms behind; frames "
          "are kept until it is done with them",
          kFenceWaitNs / 1'000'000);
    }
    if (late_.size() >= kMaxLate) {
      ihs::log::warn(
          "[VideoPlayer] dma-buf import: {} frames not drawn in time; "
          "releasing the oldest anyway",
          late_.size() + 1);
      Release(late_.front());
      late_.erase(late_.begin());
    }
    late_.push_back(held_);
    held_ = {};
    return;
  }
  Release(held_);
}

void Importer::Abandon() {
  // The fences go with the context.
  held_.sync = EGL_NO_SYNC_KHR;
  Release(held_);
  for (Held& held : late_) {
    held.sync = EGL_NO_SYNC_KHR;
    Release(held);
  }
  late_.clear();
}

void Importer::Destroy(Entry& e) {
  for (GLuint& tex : e.frame.tex) {
    if (tex != 0) {
      glDeleteTextures(1, &tex);
      tex = 0;
    }
  }
  for (EGLImageKHR& image : e.images) {
    if (image != EGL_NO_IMAGE_KHR) {
      destroy_image_(display_, image);
      image = EGL_NO_IMAGE_KHR;
    }
  }
}

void Importer::Clear() {
  ReleaseHeld();
  // Nothing is drawn after this: wait for the late ones a last time.
  for (Held& held : late_) {
    client_wait_sync_(display_, held.sync, 0, kFenceWaitNs);
    Release(held);
  }
  late_.clear();
  for (auto& e : cache_) {
    Destroy(e);
  }
  cache_.clear();
}

}  // namespace video_player_linux::dmabuf_import
