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

#ifndef PLUGINS_CAMERA_PIPEWIRE_PREVIEW_GL_H
#define PLUGINS_CAMERA_PIPEWIRE_PREVIEW_GL_H

#include <cstdint>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#include "camera_modes.h"

// Draws a camera's pictures into a framebuffer, converting YUY2 or NV12 to RGB
// on the GPU.  OpenGL ES 2.0, as the shell's contexts may be no more.  A YUY2
// or NV12 picture in a dma-buf can be drawn where it is, without a copy.
//
// Every call needs the same context current, and the GL objects are made on
// the first draw.
class PreviewGl {
 public:
  PreviewGl(CameraFormat format, int width, int height);
  ~PreviewGl() = default;
  PreviewGl(const PreviewGl&) = delete;
  PreviewGl& operator=(const PreviewGl&) = delete;

  // Draws a picture into |framebuffer|, which is |width| by |height|.  For
  // YUY2, |pixels| holds |height| rows of width * 2 bytes; for NV12, |height|
  // rows of |width| bytes of Y, then (height + 1) / 2 rows of (width + 1) / 2
  // pairs of U and V; for MJPEG, already decoded, rows of width * 3 bytes of
  // RGB.  False if the GL objects could not
  // be made.
  bool Draw(const uint8_t* pixels, GLuint framebuffer);

  // A picture in a dma-buf: rows of |stride| bytes from |offset|.  For NV12
  // the Y plane, and the UV plane in |chroma_fd|, which can be |fd|.
  struct DmaBuf {
    int fd;
    uint32_t offset;
    int stride;
    int chroma_fd{-1};
    uint32_t chroma_offset{};
    int chroma_stride{};
  };

  // With a context current: whether its display and it can draw pictures from
  // dma-bufs (EGL_EXT_image_dma_buf_import and GL_OES_EGL_image).
  static bool CanImport();

  // Draws a YUY2 or NV12 picture from a dma-buf, which the GPU reads where it
  // is.
  // Waits for the GPU: the buffer goes back to the camera after.  False if the
  // buffer cannot be imported, or the GL objects cannot be made: Draw() can
  // then copy it.
  bool DrawDmaBuf(const DmaBuf& picture, GLuint framebuffer);

  // Deletes the GL objects.  Without a context current they go with it.
  void Release();

 private:
  bool Make();
  // Makes the GL objects the first time.  False if they cannot be.
  bool Ready();
  // Draws |source| into |framebuffer|, converting it; for NV12 with U and V
  // from |chroma|, V in its green where |chroma_green| and else in its alpha.
  void DrawFrom(GLuint source,
                GLuint chroma,
                bool chroma_green,
                GLuint framebuffer) const;
  // An image of a plane of a dma-buf; EGL_NO_IMAGE_KHR if it cannot be made.
  static EGLImageKHR Import(EGLDisplay display,
                            int fd,
                            uint32_t offset,
                            int stride,
                            EGLint fourcc,
                            int width,
                            int height);
  // Makes |texture| show |image|, making it the first time.
  static bool Bind(GLuint& texture, EGLImageKHR image);

  const CameraFormat format_;
  const int width_;
  const int height_;
  // Source texels across: two pixels each for YUY2.
  const int source_width_;

  bool made_{false};
  bool failed_{false};
  GLuint program_{};
  GLuint source_{};
  // NV12's U and V, a texel of two for each two by two pixels.
  GLuint chroma_{};
  // Bound to each imported dma-buf in turn; for NV12 to its Y plane, and
  // |imported_chroma_| to its UV plane.
  GLuint imported_{};
  GLuint imported_chroma_{};
  GLint source_size_location_{-1};
  GLint chroma_size_location_{-1};
  GLint chroma_green_location_{-1};
};

#endif  // PLUGINS_CAMERA_PIPEWIRE_PREVIEW_GL_H
