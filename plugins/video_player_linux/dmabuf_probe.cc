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

#include "dmabuf_probe.h"

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#include <gst/allocators/gstdmabuf.h>
#include <gst/video/video.h>

#include <algorithm>
#include <cstring>
#include <string_view>

#include <fmt/format.h>

#include "logging/logging.h"

namespace video_player_linux::dmabuf_probe {
namespace {

constexpr uint32_t Fourcc(char a, char b, char c, char d) {
  return static_cast<uint32_t>(a) | (static_cast<uint32_t>(b) << 8) |
         (static_cast<uint32_t>(c) << 16) | (static_cast<uint32_t>(d) << 24);
}
constexpr uint32_t kNv12 = Fourcc('N', 'V', '1', '2');
constexpr uint32_t kR8 = Fourcc('R', '8', ' ', ' ');
constexpr uint32_t kGr88 = Fourcc('G', 'R', '8', '8');
constexpr uint64_t kModLinear = 0;
constexpr uint64_t kModInvalid = 0x00ffffffffffffffULL;  // implicit layout

bool HasToken(const char* list, std::string_view token) {
  if (list == nullptr) {
    return false;
  }
  std::string_view s(list);
  size_t pos = 0;
  while ((pos = s.find(token, pos)) != std::string_view::npos) {
    const size_t end = pos + token.size();
    if ((pos == 0 || s[pos - 1] == ' ') && (end == s.size() || s[end] == ' ')) {
      return true;
    }
    pos = end;
  }
  return false;
}

std::string FourccName(uint32_t f) {
  std::string s;
  for (int i = 0; i < 4; ++i) {
    const char c = static_cast<char>((f >> (8 * i)) & 0xff);
    s += (c >= ' ' && c <= '~') ? c : '?';
  }
  while (!s.empty() && s.back() == ' ') {
    s.pop_back();
  }
  return s;
}

std::string ModifierName(uint64_t m) {
  if (m == kModLinear) {
    return "LINEAR";
  }
  if (m == kModInvalid) {
    return "implicit";
  }
  return fmt::format("0x{:016x}", m);
}

bool Contains(const std::vector<uint32_t>& v, uint32_t x) {
  return std::find(v.begin(), v.end(), x) != v.end();
}

}  // namespace

EglCaps Query() {
  EglCaps caps;
  caps.queried = true;
  EGLDisplay display = eglGetCurrentDisplay();
  if (display == EGL_NO_DISPLAY) {
    ihs::log::info("[VideoPlayer] dma-buf probe: no current EGL display");
    return caps;
  }
  const char* egl_ext = eglQueryString(display, EGL_EXTENSIONS);
  caps.egl_import = HasToken(egl_ext, "EGL_EXT_image_dma_buf_import");
  caps.egl_modifiers =
      HasToken(egl_ext, "EGL_EXT_image_dma_buf_import_modifiers");
  const auto* gl_ext =
      reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
  caps.gl_image = HasToken(gl_ext, "GL_OES_EGL_image");
  caps.gl_external = HasToken(gl_ext, "GL_OES_EGL_image_external");
  caps.gl_external_essl3 = HasToken(gl_ext, "GL_OES_EGL_image_external_essl3");

  if (caps.egl_modifiers) {
    auto query_formats = reinterpret_cast<PFNEGLQUERYDMABUFFORMATSEXTPROC>(
        eglGetProcAddress("eglQueryDmaBufFormatsEXT"));
    auto query_modifiers = reinterpret_cast<PFNEGLQUERYDMABUFMODIFIERSEXTPROC>(
        eglGetProcAddress("eglQueryDmaBufModifiersEXT"));
    EGLint n = 0;
    if (query_formats != nullptr && query_formats(display, 0, nullptr, &n) &&
        n > 0) {
      std::vector<EGLint> formats(static_cast<size_t>(n));
      query_formats(display, n, formats.data(), &n);
      for (EGLint i = 0; i < n; ++i) {
        caps.formats.push_back(static_cast<uint32_t>(formats[i]));
      }
    }
    EGLint m = 0;
    if (query_modifiers != nullptr &&
        query_modifiers(display, static_cast<EGLint>(kNv12), 0, nullptr,
                        nullptr, &m) &&
        m > 0) {
      std::vector<EGLuint64KHR> mods(static_cast<size_t>(m));
      query_modifiers(display, static_cast<EGLint>(kNv12), m, mods.data(),
                      nullptr, &m);
      caps.nv12_modifiers.assign(mods.begin(), mods.begin() + m);
    }
  }

  std::string mods;
  for (uint64_t mod : caps.nv12_modifiers) {
    mods += (mods.empty() ? "" : " ") + ModifierName(mod);
  }
  ihs::log::info(
      "[VideoPlayer] dma-buf probe: EGL import {}, modifiers {}, {} formats, "
      "NV12 {} (modifiers: {}), R8+GR88 {}; GL EGL_image {}, external {} "
      "(essl3 {})",
      caps.egl_import ? "yes" : "no", caps.egl_modifiers ? "yes" : "no",
      caps.formats.size(), Contains(caps.formats, kNv12) ? "yes" : "no",
      mods.empty() ? "none listed" : mods,
      Contains(caps.formats, kR8) && Contains(caps.formats, kGr88) ? "yes"
                                                                   : "no",
      caps.gl_image ? "yes" : "no", caps.gl_external ? "yes" : "no",
      caps.gl_external_essl3 ? "yes" : "no");
  return caps;
}

void LogBuffer(GstBuffer* buffer, GstCaps* caps, const EglCaps& egl) {
  const guint n_mem = gst_buffer_n_memory(buffer);
  bool all_dmabuf = n_mem > 0;
  std::string allocator = "?";
  std::string fds;
  for (guint i = 0; i < n_mem; ++i) {
    GstMemory* mem = gst_buffer_peek_memory(buffer, i);
    if (i == 0 && mem->allocator != nullptr &&
        mem->allocator->mem_type != nullptr) {
      allocator = mem->allocator->mem_type;
    }
    if (gst_is_dmabuf_memory(mem)) {
      fds += (fds.empty() ? "" : ",") +
             std::to_string(gst_dmabuf_memory_get_fd(mem));
    } else {
      all_dmabuf = false;
    }
  }

  // Format and modifier: DMA_DRM caps carry them as drm-format
  // "FOURCC[:0xMODIFIER]"; system-memory caps name a GstVideoFormat, whose
  // layout is implicit.
  uint32_t fourcc = 0;
  uint64_t modifier = kModInvalid;
  std::string format_desc = "?";
  if (caps != nullptr && gst_caps_get_size(caps) > 0) {
    const GstStructure* st = gst_caps_get_structure(caps, 0);
    const gchar* format = gst_structure_get_string(st, "format");
    if (format != nullptr && std::string_view(format) == "DMA_DRM") {
      const gchar* drm = gst_structure_get_string(st, "drm-format");
      if (drm != nullptr && std::strlen(drm) >= 4) {
        fourcc = Fourcc(drm[0], drm[1], drm[2], drm[3]);
        if (drm[4] == ':') {
          modifier = std::strtoull(drm + 5, nullptr, 16);
        }
        format_desc = drm;
      }
    } else if (format != nullptr) {
      fourcc = gst_video_format_to_fourcc(gst_video_format_from_string(format));
      format_desc = format;
    }
  }

  std::string planes = "no video meta";
  if (const GstVideoMeta* meta = gst_buffer_get_video_meta(buffer)) {
    planes = fmt::format("{}x{}, {} planes:", meta->width, meta->height,
                         meta->n_planes);
    for (guint p = 0; p < meta->n_planes; ++p) {
      planes += fmt::format(" [offset {} stride {}]", meta->offset[p],
                            meta->stride[p]);
    }
  }

  std::string verdict;
  if (!all_dmabuf) {
    verdict = "no: not a dma-buf";
  } else if (!egl.egl_import) {
    verdict = "no: EGL has no dma-buf import";
  } else if (!egl.formats.empty() && !Contains(egl.formats, fourcc)) {
    verdict = "no: EGL does not import " + FourccName(fourcc);
  } else if (modifier != kModInvalid && egl.egl_modifiers &&
             std::find(egl.nv12_modifiers.begin(), egl.nv12_modifiers.end(),
                       modifier) == egl.nv12_modifiers.end() &&
             fourcc == kNv12) {
    verdict = "no: EGL does not list modifier " + ModifierName(modifier);
  } else {
    std::string modes;
    if (egl.gl_image && egl.gl_external) {
      modes = "external";
    }
    if (egl.gl_image && Contains(egl.formats, kR8) &&
        Contains(egl.formats, kGr88)) {
      modes += std::string(modes.empty() ? "" : ", ") + "per-plane";
    }
    verdict = modes.empty() ? "no: GL cannot sample an EGLImage"
                            : "yes (" + modes + ")";
  }

  ihs::log::info(
      "[VideoPlayer] dma-buf probe: decoder frame {} modifier {}, {} "
      "memories from '{}'{}, {}; importable: {}",
      format_desc, ModifierName(modifier), n_mem, allocator,
      fds.empty() ? "" : " (dma-buf fds " + fds + ")", planes, verdict);
}

}  // namespace video_player_linux::dmabuf_probe
