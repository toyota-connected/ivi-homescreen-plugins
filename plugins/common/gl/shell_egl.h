// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#pragma once

#include <optional>

#include <ihs/platform_view.h>

#include "gl/gl_context.h"

namespace plugin_common {

// The shell's EGL handles for a GlContext of one's own, or empty on a backend
// without EGL.  On the platform thread.
inline std::optional<ShellEgl> ShellEglFromShell() {
  IhsEglContext egl{};
  egl.struct_size = sizeof(egl);
  if (ihs_pv_egl_context(&egl) != IHS_PV_OK) {
    return std::nullopt;
  }
  return ShellEgl{static_cast<EGLDisplay>(egl.egl_display),
                  static_cast<EGLConfig>(egl.egl_config),
                  static_cast<EGLContext>(egl.egl_context)};
}

}  // namespace plugin_common
