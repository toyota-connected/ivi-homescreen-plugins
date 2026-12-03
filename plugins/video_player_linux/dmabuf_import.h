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

#pragma once

#include <cstdint>
#include <vector>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include <gst/gst.h>
#include <gst/video/video.h>

#include "dmabuf_probe.h"

// Imports an NV12 frame whose planes are dma-bufs as one EGLImage, bound to a
// GL_TEXTURE_EXTERNAL_OES texture the renderer samples in place: no CPU read,
// no upload.  The driver converts YUV to RGB, guided by the stream's
// colorimetry.  Every call needs the texture context current.
namespace video_player_linux::dmabuf_import {

class Importer {
 public:
  // Whether |caps| allow importing NV12 for an external texture.
  static bool Usable(const dmabuf_probe::EglCaps& caps);

  // Resolves the entry points.  False if one is missing.
  bool Init();

  // The external texture holding |buffer|, or 0 when it cannot be imported
  // (not all dma-buf, not NV12, or the driver refused); the caller then takes
  // the upload path for this frame.
  GLuint Import(GstBuffer* buffer, const GstVideoInfo& info);

  // Counts the frame's outcome and logs the totals every 300 frames:
  // imported, or uploaded because the buffer was not a dma-buf / not NV12
  // / failed to import.
  void Count(bool imported);

  // Consecutive failed imports; the caller gives up past a limit.
  [[nodiscard]] int failures() const { return failures_; }

  // Destroys every cached image and texture.
  void Clear();

 private:
  struct Entry {
    uint64_t dev{0};
    uint64_t ino{0};
    std::vector<uint64_t> layout;  // offsets, strides, width, height
    EGLImageKHR image{EGL_NO_IMAGE_KHR};
    GLuint texture{0};
    uint64_t last_used{0};
  };

  void Destroy(Entry& e);

  static constexpr size_t kMaxEntries = 8;

  EGLDisplay display_{EGL_NO_DISPLAY};
  PFNEGLCREATEIMAGEKHRPROC create_image_{nullptr};
  PFNEGLDESTROYIMAGEKHRPROC destroy_image_{nullptr};
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_{nullptr};
  std::vector<Entry> cache_;
  uint64_t tick_{0};
  int failures_{0};
  uint64_t imported_{0};
  uint64_t uploaded_{0};
  const char* last_reason_{"none"};
};

}  // namespace video_player_linux::dmabuf_import
