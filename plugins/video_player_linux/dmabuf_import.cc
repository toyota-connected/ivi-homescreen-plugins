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
#include <cstring>
#include <string>

#include <gst/allocators/gstdmabuf.h>

#include "logging/logging.h"

namespace video_player_linux::dmabuf_import {
namespace {

constexpr EGLint kNv12 = 0x3231564e;  // DRM_FORMAT_NV12
constexpr EGLint kR8 = 0x20203852;    // DRM_FORMAT_R8
constexpr EGLint kGr88 = 0x38385247;  // DRM_FORMAT_GR88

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
  return mode == Mode::kExternal ? "external texture" : "per-plane R8/GR88";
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

bool Importer::Usable(const dmabuf_probe::EglCaps& caps, const Mode mode) {
  if (!caps.egl_import || !caps.gl_image) {
    return false;
  }
  if (mode == Mode::kExternal) {
    return caps.gl_external && Lists(caps, kNv12);
  }
  return Lists(caps, kR8) && Lists(caps, kGr88);
}

bool Importer::Init(const Mode mode) {
  mode_ = mode;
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
  if (GST_VIDEO_INFO_FORMAT(&info) != GST_VIDEO_FORMAT_NV12) {
    last_reason_ = "not NV12";
    return {};
  }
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
  const auto width = static_cast<EGLint>(GST_VIDEO_INFO_WIDTH(&info));
  const auto height = static_cast<EGLint>(GST_VIDEO_INFO_HEIGHT(&info));
  GstMemory* plane0_mem = nullptr;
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
      return {};
    }
    GstMemory* mem = gst_buffer_peek_memory(buffer, idx);
    if (p == 0) {
      plane0_mem = mem;
    }
    fd[p] = gst_dmabuf_memory_get_fd(mem);
    offset[p] = static_cast<EGLint>(mem->offset + skip);
  }

  struct stat st {};
  if (fstat(fd[0], &st) != 0) {
    ++failures_;
    return {};
  }
  const std::vector<uint64_t> layout = {
      static_cast<uint64_t>(offset[0]), static_cast<uint64_t>(offset[1]),
      static_cast<uint64_t>(pitch[0]),  static_cast<uint64_t>(pitch[1]),
      static_cast<uint64_t>(width),     static_cast<uint64_t>(height)};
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
  if (!cache_.empty() && (cache_.front().layout[4] != layout[4] ||
                          cache_.front().layout[5] != layout[5])) {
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
  if (mode_ == Mode::kExternal) {
    const GstVideoColorimetry& color = GST_VIDEO_INFO_COLORIMETRY(&info);
    const EGLint extra[] = {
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
    e.images[0] =
        CreateImage(kNv12, width, height, fd[0], offset[0], pitch[0], extra);
  } else {
    e.images[0] =
        CreateImage(kR8, width, height, fd[0], offset[0], pitch[0], nullptr);
    if (e.images[0] != EGL_NO_IMAGE_KHR) {
      // 4:2:0: the UV plane is half the size, rounded up.
      e.images[1] = CreateImage(kGr88, (width + 1) / 2, (height + 1) / 2, fd[1],
                                offset[1], pitch[1], nullptr);
    }
  }
  const bool created =
      e.images[0] != EGL_NO_IMAGE_KHR &&
      (mode_ == Mode::kExternal || e.images[1] != EGL_NO_IMAGE_KHR);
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
    e.frame.tex[0] = BindTexture(GL_TEXTURE_2D, e.images[0]);
    e.frame.tex[1] = BindTexture(GL_TEXTURE_2D, e.images[1]);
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
  held_ = gst_buffer_ref(buffer);
  held_sync_ = sync;
}

void Importer::ReleaseHeld() {
  if (held_sync_ != EGL_NO_SYNC_KHR) {
    if (client_wait_sync_(display_, held_sync_, 0, kFenceWaitNs) !=
        EGL_CONDITION_SATISFIED_KHR) {
      ihs::log::warn(
          "[VideoPlayer] dma-buf import: frame fence not signaled in {} ms; "
          "releasing the frame anyway",
          kFenceWaitNs / 1'000'000);
    }
    destroy_sync_(display_, held_sync_);
    held_sync_ = EGL_NO_SYNC_KHR;
  }
  if (held_ != nullptr) {
    gst_buffer_unref(held_);
    held_ = nullptr;
  }
}

void Importer::Abandon() {
  held_sync_ = EGL_NO_SYNC_KHR;  // goes with the context
  if (held_ != nullptr) {
    gst_buffer_unref(held_);
    held_ = nullptr;
  }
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
  for (auto& e : cache_) {
    Destroy(e);
  }
  cache_.clear();
}

}  // namespace video_player_linux::dmabuf_import
