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

#include <atomic>
#include <cstdint>
#include <memory>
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

  // Call once the frame |buffer| was imported for has been drawn.  The buffer
  // stays referenced until the GPU is done reading it: behind an EGL fence,
  // released when the next frame is submitted.  Without EGL_KHR_fence_sync
  // this waits for the draw (glFinish) and holds nothing.
  void Submitted(GstBuffer* buffer);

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

  // Releases the held frame and destroys every cached image and texture.
  void Clear();

  // For teardown without a context: drops the held frame's reference (the
  // GPU is gone with the context) and leaves the GL and EGL objects to it.
  void Abandon();

 private:
  struct Entry {
    uint64_t dev{0};
    uint64_t ino{0};
    std::vector<uint64_t> layout;  // offsets, strides, width, height
    EGLImageKHR image{EGL_NO_IMAGE_KHR};
    GLuint texture{0};
    uint64_t last_used{0};
    // Set when the decoder frees the memory the image was made from (any
    // thread); the entry is destroyed on the next import.
    std::shared_ptr<std::atomic<bool>> gone;
  };

  void Destroy(Entry& e);
  // Waits up to kFenceWaitNs for the held frame's fence, then unrefs it.
  void ReleaseHeld();

  // Starting cache size, and the cap it may grow to when the decoder's pool
  // is larger: an image evicted while still in rotation means the pool did
  // not fit.
  static constexpr size_t kInitialEntries = 8;
  static constexpr size_t kMaxEntries = 32;
  // A frame period is at most ~40 ms; a fence still unsignaled past this is
  // a stuck GPU, and holding the decoder's buffer longer would stall it.
  static constexpr EGLTimeKHR kFenceWaitNs = 100'000'000;

  EGLDisplay display_{EGL_NO_DISPLAY};
  PFNEGLCREATEIMAGEKHRPROC create_image_{nullptr};
  PFNEGLDESTROYIMAGEKHRPROC destroy_image_{nullptr};
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_{nullptr};
  PFNEGLCREATESYNCKHRPROC create_sync_{nullptr};
  PFNEGLDESTROYSYNCKHRPROC destroy_sync_{nullptr};
  PFNEGLCLIENTWAITSYNCKHRPROC client_wait_sync_{nullptr};
  // The last frame drawn, and the fence its draw signals.
  GstBuffer* held_{nullptr};
  EGLSyncKHR held_sync_{EGL_NO_SYNC_KHR};
  std::vector<Entry> cache_;
  size_t capacity_{kInitialEntries};
  uint64_t created_{0};
  uint64_t tick_{0};
  int failures_{0};
  uint64_t imported_{0};
  uint64_t uploaded_{0};
  const char* last_reason_{"none"};
};

}  // namespace video_player_linux::dmabuf_import
