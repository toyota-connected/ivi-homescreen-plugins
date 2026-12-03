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
#include <string>
#include <vector>

#include <gst/gst.h>

// Reports whether the decoder's frames could be imported as dma-bufs on the
// EGL path, without importing anything: what the EGL display and GL context
// accept, and what the decoder actually hands over.  Logging only; the frames
// still take the upload path.
namespace video_player_linux::dmabuf_probe {

struct EglCaps {
  bool queried{false};
  bool egl_import{false};         // EGL_EXT_image_dma_buf_import
  bool egl_modifiers{false};      // ..._import_modifiers
  bool gl_image{false};           // GL_OES_EGL_image
  bool gl_external{false};        // GL_OES_EGL_image_external
  bool gl_external_essl3{false};  // ..._external_essl3
  std::vector<uint32_t> formats;  // DRM fourccs eglQueryDmaBufFormatsEXT lists
  std::vector<uint64_t> nv12_modifiers;  // eglQueryDmaBufModifiersEXT, NV12
};

// With the texture context current.  Logs one line.
EglCaps Query();

// Logs what one buffer from the decoder is, and whether it could be imported.
// |caps| are the buffer's caps.
void LogBuffer(GstBuffer* buffer, GstCaps* caps, const EglCaps& egl);

}  // namespace video_player_linux::dmabuf_probe
