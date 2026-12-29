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

#include <GLES2/gl2.h>

#include "camera_modes.h"

// Draws a camera's pictures into a framebuffer, converting YUY2 or NV12 to RGB
// on the GPU.  OpenGL ES 2.0, as the shell's contexts may be no more.  A YUY2
// picture in a dma-buf can be drawn where it is, without a copy.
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

  // A YUY2 picture in a dma-buf: rows of |stride| bytes from |offset|.
  struct DmaBuf {
    int fd;
    uint32_t offset;
    int stride;
  };

  // With a context current: whether its display and it can draw pictures from
  // dma-bufs (EGL_EXT_image_dma_buf_import and GL_OES_EGL_image).
  static bool CanImport();

  // Draws a YUY2 picture from a dma-buf, which the GPU reads where it is.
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
  // Draws |source| into |framebuffer|, converting it.
  void DrawFrom(GLuint source, GLuint framebuffer) const;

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
  // Bound to each imported dma-buf in turn.
  GLuint imported_{};
  GLint source_size_location_{-1};
  GLint chroma_size_location_{-1};
};

#endif  // PLUGINS_CAMERA_PIPEWIRE_PREVIEW_GL_H
