// Copyright 2026 Toyota Connected North America
// SPDX-License-Identifier: Apache-2.0

#include "gl/gl_context.h"

#include <cstdlib>
#include <string_view>

#include <flutter/texture_registrar.h>
#include <fmt/format.h>

#include "logging/logging.h"

namespace plugin_common {

namespace {

// The shell's texture context is current on one thread at a time, and every
// owner that falls back to it, in any plugin, takes it.
std::mutex& SharedMutex() {
  static std::mutex mutex;
  return mutex;
}

bool HasExtension(const char* extensions, const std::string_view name) {
  if (extensions == nullptr) {
    return false;
  }
  for (std::string_view rest(extensions); !rest.empty();) {
    const size_t end = rest.find(' ');
    if (rest.substr(0, end) == name) {
      return true;
    }
    if (end == std::string_view::npos) {
      break;
    }
    rest.remove_prefix(end + 1);
  }
  return false;
}

}  // namespace

GlContext::GlContext(flutter::TextureRegistrar* textures,
                     const std::optional<ShellEgl>& shell,
                     const std::string_view force_shared)
    : textures_(textures) {
  const std::string name(force_shared);
  const char* env = name.empty() ? nullptr : std::getenv(name.c_str());
  if (env != nullptr && std::string_view(env) == "1") {
    shared_reason_ = name + "=1";
    return;
  }
  if (!shell || shell->display == EGL_NO_DISPLAY ||
      shell->share_context == EGL_NO_CONTEXT) {
    shared_reason_ = "the shell gives no EGL context";
    return;
  }
  // Without it shutdown would not wait for the work before it destroys the
  // display.
  if (!textures_->TextureBeginWork()) {
    shared_reason_ = "the shell cannot wait for the work";
    return;
  }
  if (!HasExtension(eglQueryString(shell->display, EGL_EXTENSIONS),
                    "EGL_KHR_surfaceless_context")) {
    shared_reason_ = "no EGL_KHR_surfaceless_context";
    textures_->TextureEndWork();
    return;
  }
  // The same version as the context it shares with.
  EGLint version = 2;
  eglQueryContext(shell->display, shell->share_context,
                  EGL_CONTEXT_CLIENT_VERSION, &version);
  eglBindAPI(EGL_OPENGL_ES_API);
  const EGLint attributes[] = {EGL_CONTEXT_CLIENT_VERSION, version, EGL_NONE};
  EGLContext context = eglCreateContext(shell->display, shell->config,
                                        shell->share_context, attributes);
  if (context == EGL_NO_CONTEXT) {
    shared_reason_ = fmt::format("eglCreateContext failed: 0x{:X}",
                                 static_cast<unsigned>(eglGetError()));
  } else {
    own_ = true;
    display_ = shell->display;
    context_ = context;
  }
  textures_->TextureEndWork();
}

void GlContext::Destroy() {
  if (!own_) {
    return;
  }
  std::lock_guard lock(mutex_);
  if (context_ == EGL_NO_CONTEXT) {
    return;
  }
  if (BeginWork()) {
    eglDestroyContext(display_, context_);
    EndWork();
  }
  context_ = EGL_NO_CONTEXT;
}

bool GlContext::BeginWork() {
  if (stopped_.load(std::memory_order_acquire)) {
    return false;
  }
  if (!textures_->TextureBeginWork()) {
    stopped_.store(true, std::memory_order_release);
    return false;
  }
  return true;
}

void GlContext::EndWork() {
  textures_->TextureEndWork();
}

GlContext::Scope::Scope(GlContext& context) : context_(context) {
  if (!context_.own_) {
    lock_ = std::unique_lock(SharedMutex());
    current_ = context_.textures_->TextureMakeCurrent();
    return;
  }
  lock_ = std::unique_lock(context_.mutex_);
  if (context_.context_ == EGL_NO_CONTEXT || !context_.BeginWork()) {
    return;
  }
  working_ = true;
  current_ = eglMakeCurrent(context_.display_, EGL_NO_SURFACE, EGL_NO_SURFACE,
                            context_.context_) == EGL_TRUE;
  if (!current_) {
    ihs::log::error("[GlContext] cannot make the context current: 0x{:X}",
                    eglGetError());
  }
}

GlContext::Scope::~Scope() {
  if (!context_.own_) {
    if (current_) {
      context_.textures_->TextureClearCurrent();
    }
    return;
  }
  if (current_) {
    eglMakeCurrent(context_.display_, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);
  }
  if (working_) {
    context_.EndWork();
  }
}

}  // namespace plugin_common
