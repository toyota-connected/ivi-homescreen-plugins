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

#include <algorithm>
#include <array>
#include <string>

#include <gst/allocators/gstdmabuf.h>

#include "logging/logging.h"

namespace video_player_linux::dmabuf_import {
namespace {

constexpr EGLint kNv12 = 0x3231564e;  // DRM_FORMAT_NV12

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

bool Importer::Usable(const dmabuf_probe::EglCaps& caps) {
  const bool nv12 =
      caps.formats.empty() ||
      std::find(caps.formats.begin(), caps.formats.end(),
                static_cast<uint32_t>(kNv12)) != caps.formats.end();
  return caps.egl_import && caps.gl_image && caps.gl_external && nv12;
}

bool Importer::Init() {
  display_ = eglGetCurrentDisplay();
  create_image_ = reinterpret_cast<PFNEGLCREATEIMAGEKHRPROC>(
      eglGetProcAddress("eglCreateImageKHR"));
  destroy_image_ = reinterpret_cast<PFNEGLDESTROYIMAGEKHRPROC>(
      eglGetProcAddress("eglDestroyImageKHR"));
  image_target_ = reinterpret_cast<PFNGLEGLIMAGETARGETTEXTURE2DOESPROC>(
      eglGetProcAddress("glEGLImageTargetTexture2DOES"));
  return display_ != EGL_NO_DISPLAY && create_image_ != nullptr &&
         destroy_image_ != nullptr && image_target_ != nullptr;
}

GLuint Importer::Import(GstBuffer* buffer, const GstVideoInfo& info) {
  if (GST_VIDEO_INFO_FORMAT(&info) != GST_VIDEO_FORMAT_NV12) {
    last_reason_ = "not NV12";
    return 0;
  }
  const guint n_mem = gst_buffer_n_memory(buffer);
  for (guint i = 0; i < n_mem; ++i) {
    if (!gst_is_dmabuf_memory(gst_buffer_peek_memory(buffer, i))) {
      last_reason_ = "not a dma-buf";
      return 0;  // system memory: the upload path's case, not a failure
    }
  }

  // Each plane's fd and offset within it: GstVideoMeta when the decoder
  // padded or offset its planes, the negotiated layout otherwise.
  const GstVideoMeta* meta = gst_buffer_get_video_meta(buffer);
  const auto width = static_cast<EGLint>(GST_VIDEO_INFO_WIDTH(&info));
  const auto height = static_cast<EGLint>(GST_VIDEO_INFO_HEIGHT(&info));
  std::array<int, 2> fd{};
  std::array<EGLint, 2> offset{};
  std::array<EGLint, 2> pitch{};
  for (guint p = 0; p < 2; ++p) {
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
      return 0;
    }
    GstMemory* mem = gst_buffer_peek_memory(buffer, idx);
    fd[p] = gst_dmabuf_memory_get_fd(mem);
    offset[p] = static_cast<EGLint>(mem->offset + skip);
  }

  struct stat st {};
  if (fstat(fd[0], &st) != 0) {
    ++failures_;
    return 0;
  }
  const std::vector<uint64_t> layout = {
      static_cast<uint64_t>(offset[0]), static_cast<uint64_t>(offset[1]),
      static_cast<uint64_t>(pitch[0]),  static_cast<uint64_t>(pitch[1]),
      static_cast<uint64_t>(width),     static_cast<uint64_t>(height)};
  for (auto& e : cache_) {
    if (e.dev == static_cast<uint64_t>(st.st_dev) &&
        e.ino == static_cast<uint64_t>(st.st_ino) && e.layout == layout) {
      e.last_used = ++tick_;
      failures_ = 0;
      return e.texture;
    }
  }

  const GstVideoColorimetry& color = GST_VIDEO_INFO_COLORIMETRY(&info);
  const EGLint attribs[] = {
      EGL_WIDTH,
      width,
      EGL_HEIGHT,
      height,
      EGL_LINUX_DRM_FOURCC_EXT,
      kNv12,
      EGL_DMA_BUF_PLANE0_FD_EXT,
      fd[0],
      EGL_DMA_BUF_PLANE0_OFFSET_EXT,
      offset[0],
      EGL_DMA_BUF_PLANE0_PITCH_EXT,
      pitch[0],
      EGL_DMA_BUF_PLANE1_FD_EXT,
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
  };
  last_reason_ = "eglCreateImage failed";
  EGLImageKHR image = create_image_(display_, EGL_NO_CONTEXT,
                                    EGL_LINUX_DMA_BUF_EXT, nullptr, attribs);
  if (image == EGL_NO_IMAGE_KHR) {
    if (failures_++ == 0) {
      ihs::log::warn(
          "[VideoPlayer] dma-buf import: eglCreateImage failed "
          "(0x{:x}); uploading instead",
          eglGetError());
    }
    return 0;
  }

  Entry e;
  e.dev = static_cast<uint64_t>(st.st_dev);
  e.ino = static_cast<uint64_t>(st.st_ino);
  e.layout = layout;
  e.image = image;
  glGenTextures(1, &e.texture);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, e.texture);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  image_target_(GL_TEXTURE_EXTERNAL_OES, image);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
  e.last_used = ++tick_;

  if (cache_.size() >= kMaxEntries) {
    auto oldest = std::min_element(cache_.begin(), cache_.end(),
                                   [](const Entry& a, const Entry& b) {
                                     return a.last_used < b.last_used;
                                   });
    Destroy(*oldest);
    cache_.erase(oldest);
  }
  cache_.push_back(std::move(e));
  failures_ = 0;
  return cache_.back().texture;
}

void Importer::Count(const bool imported) {
  (imported ? imported_ : uploaded_)++;
  if ((imported_ + uploaded_) % 300 == 0) {
    ihs::log::info(
        "[VideoPlayer] dma-buf import: {} frames imported, {} uploaded{}",
        imported_, uploaded_,
        uploaded_ == 0 ? ""
                       : std::string(" (last reason: ") + last_reason_ + ")");
  }
}

void Importer::Destroy(Entry& e) {
  if (e.texture != 0) {
    glDeleteTextures(1, &e.texture);
    e.texture = 0;
  }
  if (e.image != EGL_NO_IMAGE_KHR) {
    destroy_image_(display_, e.image);
    e.image = EGL_NO_IMAGE_KHR;
  }
}

void Importer::Clear() {
  for (auto& e : cache_) {
    Destroy(e);
  }
  cache_.clear();
}

}  // namespace video_player_linux::dmabuf_import
