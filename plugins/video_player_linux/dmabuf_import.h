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

#include <array>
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

// Imports an NV12 frame whose planes are dma-bufs so the renderer samples it
// in place: no CPU read, no upload.  Two modes:
// - external: one EGLImage of the whole frame, bound to a
//   GL_TEXTURE_EXTERNAL_OES texture; the driver converts YUV to RGB, guided by
//   the stream's colorimetry.
// - per-plane: an R8 EGLImage of the Y plane and a GR88 one of the
//   interleaved UV plane, bound to GL_TEXTURE_2D textures; the renderer
//   converts, with the matrix YuvToRgb gives.  For a GPU that imports single
//   planes but not NV12 as a whole.
// Every call needs the texture context current.
namespace video_player_linux::dmabuf_import {

enum class Mode { kExternal, kPlanes };

const char* ModeName(Mode mode);

// The YUV to RGB conversion for |color|: rgb = matrix * (yuv - offset), with
// |matrix| column-major (for glUniformMatrix3fv) and yuv each in [0, 1].
// An unknown matrix is taken as BT.601, as the external mode's hint does.
// Picture settings, as GStreamer's videobalance takes them: brightness and
// hue in [-1, 1], contrast and saturation in [0, 2].
struct Balance {
  float brightness{0.0f};
  float contrast{1.0f};
  float saturation{1.0f};
  float hue{0.0f};

  [[nodiscard]] bool IsDefault() const {
    return brightness == 0.0f && contrast == 1.0f && saturation == 1.0f &&
           hue == 0.0f;
  }
};

// Folds |balance| into a conversion YuvToRgb gave, so that the shader which
// converts a frame applies it at no cost: luma scaled by the contrast about
// black and moved by the brightness, color turned by the hue (1 is half a
// turn) and scaled by the saturation.
void ApplyBalance(const Balance& balance,
                  std::array<float, 9>& matrix,
                  std::array<float, 3>& offset);

// The same settings for a frame that is RGB already (an external texture,
// which the driver converts): rgb' = matrix * rgb + offset, with |matrix|
// column-major.  |color| is what the frame was converted by.
void RgbBalance(const GstVideoColorimetry& color,
                const Balance& balance,
                std::array<float, 9>& matrix,
                std::array<float, 3>& offset);

void YuvToRgb(const GstVideoColorimetry& color,
              std::array<float, 9>& matrix,
              std::array<float, 3>& offset);

// Fills in what the colorimetry in |caps| leaves out, for videoconvert.  False
// if there was nothing to fill in.
// - The matrix: GStreamer's default for the frame size, BT.601 for gray.
//   Without one videoconvert puts part of a gray frame's brightness in the
//   color planes, and YUV loses its range too: gst_video_info_from_caps drops
//   the whole colorimetry for a default.
// - The range of YUV: limited, which is how video is coded unless it says
//   otherwise.  It can be lost on the way (h264parse does not pass it on), and
//   videoconvert may take an unknown one as full.  Gray is left as full.
bool FillColorimetry(const GstCaps* caps, GstVideoColorimetry& color);

// What to ask videoconvert for, to turn |caps| into YUV of |format|.  Gray
// keeps its range: GStreamer 1.26 does not scale it to another, yet labels the
// result as if it had.  The caller owns the result.
GstCaps* YuvCaps(const GstCaps* caps, const char* format);

// The textures a frame was imported to.  tex[0] is the external texture, or
// the Y plane's; per-plane, tex[1] holds the UV plane (NV12) or the U plane
// with tex[2] the V plane (I420).  tex[0] is 0 when not imported.
struct Frame {
  std::array<GLuint, 3> tex{};
};

// GStreamer's name for NV12 in 128-pixel columns (Broadcom SAND128), what a
// Raspberry Pi's HEVC decoder produces.  Compared by name: only GStreamer
// builds for those boards have the format.
bool IsColumnNv12(GstVideoFormat format);

// How to describe a column NV12 frame to EGL.  Each plane is a run of
// 128-pixel columns, |rows| rows each.  Two layouts exist:
// - a buffer a plane (Raspberry Pi kernel 6.12 and later): the modifier
//   carries no height, and each plane's pitch is its own rows a column;
// - one buffer, each column its luma rows and then its chroma rows: the
//   modifier carries the rows a column, and the chroma plane begins where
//   the first column's does.  Not met on a board yet.
struct ColumnLayout {
  uint64_t modifier{0};
  std::array<EGLint, 2> offset{};  // added to each plane's place in its buffer
  std::array<EGLint, 2> pitch{};
  std::array<EGLint, 2> rows{};  // a column, by buffer; the second is 0 for one
  EGLint columns_width{0};       // the width in whole columns
};

// The layout of a |width| by |height| frame.  |y_tiles| is the tile count of
// GStreamer's video meta (GST_VIDEO_TILE_Y_TILES of the stride), 8 luma rows
// each, or 0 when there is none; |split| is a buffer a plane.
ColumnLayout ColumnNv12Layout(EGLint width,
                              EGLint height,
                              EGLint y_tiles,
                              bool split);

class Importer {
 public:
  // Whether |caps| allow importing NV12 in |mode|.
  static bool Usable(const dmabuf_probe::EglCaps& caps, Mode mode);

  // Whether |caps| allow importing column NV12: as an external texture, with
  // the SAND128 modifier listed for NV12.  No other path draws that format, so
  // the caller asks before sending it to the sink unconverted.
  static bool ColumnUsable(const dmabuf_probe::EglCaps& caps);

  // Resolves the entry points.  False if one is missing.
  bool Init(Mode mode, const dmabuf_probe::EglCaps& caps);

  [[nodiscard]] Mode mode() const { return mode_; }

  // Call once the frame |buffer| was imported for has been drawn.  The buffer
  // stays referenced until the GPU is done reading it: behind an EGL fence,
  // released when the next frame is submitted.  Without EGL_KHR_fence_sync
  // this waits for the draw (glFinish) and holds nothing.
  void Submitted(GstBuffer* buffer);

  // The textures holding |buffer|, an NV12, I420 or column NV12 frame; tex[0]
  // is 0 when it cannot be imported (not all dma-buf, another format, or the
  // driver refused), and the caller then takes the upload path for this frame.
  Frame Import(GstBuffer* buffer, const GstVideoInfo& info);

  // Columns and rows at the right and bottom of each frame that are not
  // picture, which the images made from here on leave out.  The planes stay
  // where the frame has them, so nothing is copied.
  void SetPadding(int right, int bottom) {
    pad_right_ = right;
    pad_bottom_ = bottom;
  }

  // Counts the frame's outcome and logs the totals every 300 frames:
  // imported, or uploaded because the buffer was not a dma-buf / not NV12
  // / failed to import.
  void Count(bool imported);

  // Why the last frame was not imported.
  [[nodiscard]] const char* last_reason() const { return last_reason_; }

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
    std::vector<uint64_t> layout;  // size, format, offsets, strides
    std::array<EGLImageKHR, 3> images{EGL_NO_IMAGE_KHR, EGL_NO_IMAGE_KHR,
                                      EGL_NO_IMAGE_KHR};
    Frame frame;
    uint64_t last_used{0};
    // Set when the decoder frees the memory the image was made from (any
    // thread); the entry is destroyed on the next import.
    std::shared_ptr<std::atomic<bool>> gone;
  };

  void Destroy(Entry& e);
  // An EGLImage of one dma-buf region, or EGL_NO_IMAGE_KHR.  |extra| holds
  // further attribute pairs (plane 1, color hints), EGL_NONE-terminated.
  EGLImageKHR CreateImage(EGLint fourcc,
                          EGLint width,
                          EGLint height,
                          int fd,
                          EGLint offset,
                          EGLint pitch,
                          const EGLint* extra);
  // A texture of |target| bound to |image|.
  GLuint BindTexture(GLenum target, EGLImageKHR image);
  // A frame drawn, and the fence its draw signals.
  struct Held {
    GstBuffer* buffer{nullptr};
    EGLSyncKHR sync{EGL_NO_SYNC_KHR};
  };

  // Waits up to kFenceWaitNs for the held frame's fence, then unrefs it.  One
  // the GPU still reads by then is moved to |late_|.
  void ReleaseHeld();
  // Unrefs the late frames the GPU is done with, without waiting.
  void ReleaseLate();
  // Destroys the fence and unrefs the buffer.
  void Release(Held& held) const;

  // Starting cache size, and the cap it may grow to when the decoder's pool
  // is larger: an image evicted while still in rotation means the pool did
  // not fit.
  static constexpr size_t kInitialEntries = 8;
  static constexpr size_t kMaxEntries = 32;
  // A frame period is at most ~40 ms.  An overloaded GPU can take longer than
  // this; the frame is then kept, since the decoder would write into a buffer
  // the GPU still reads.
  static constexpr EGLTimeKHR kFenceWaitNs = 100'000'000;
  // Frames kept that way.  With more the GPU is taken to be stuck, and they
  // are let go so that the decoder does not run out of buffers.
  static constexpr size_t kMaxLate = 3;

  Mode mode_{Mode::kExternal};
  // Whether EGL lists YU12, for an I420 frame as one external image.
  bool external_yu12_{false};
  EGLDisplay display_{EGL_NO_DISPLAY};
  PFNEGLCREATEIMAGEKHRPROC create_image_{nullptr};
  PFNEGLDESTROYIMAGEKHRPROC destroy_image_{nullptr};
  PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_{nullptr};
  PFNEGLCREATESYNCKHRPROC create_sync_{nullptr};
  PFNEGLDESTROYSYNCKHRPROC destroy_sync_{nullptr};
  PFNEGLCLIENTWAITSYNCKHRPROC client_wait_sync_{nullptr};
  // The last frame drawn.
  Held held_;
  // Frames whose fence had not signaled in time, oldest first.
  std::vector<Held> late_;
  bool late_warned_{false};
  std::vector<Entry> cache_;
  size_t capacity_{kInitialEntries};
  uint64_t created_{0};
  uint64_t tick_{0};
  int failures_{0};
  int pad_right_{0};
  int pad_bottom_{0};
  uint64_t imported_{0};
  uint64_t uploaded_{0};
  const char* last_reason_{"none"};
};

}  // namespace video_player_linux::dmabuf_import
